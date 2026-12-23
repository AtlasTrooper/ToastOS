#include "ahci.h"

#pragma region PCI_DEFS

#define NUM_PORTS 32

#define PCI_ADDR 0xCF8
#define PCI_DATA 0xCFC

#define PCI_REG_ID 0x00
#define PCI_REG_CMD 0x04
#define PCI_REG_TYPE 0x08

// Global PCI locations
#define PCI_REG_HEADER          0x0C    /* [23:16] header type (bit7 = multifn) */
#define PCI_REG_BAR5            0x24    // ABAR
#define PCI_REG_CAP_PTR         0x34    /* [7:0] capabilities list pointer      */
#define PCI_REG_INT             0x3C    /* [7:0] interrupt line [15:8] pin      */

// PCI_CMD_REG_structure
#define PCI_CMD_IO_SPACE        (1u << 0)
#define PCI_CMD_MEM_SPACE       (1u << 1)
#define PCI_CMD_BUS_MASTER      (1u << 2)
#define PCI_CMD_INT_DISABLE     (1u << 10)

// Class codes
#define PCI_CLASS_MASS_STORAGE  0x01
#define PCI_SUBCLASS_SATA       0x06
#define PCI_PROGIF_AHCI         0x01

// no device
#define NO_DEVICE_VENDOR_PORT 0xFFFF
#define NO_DEVICE_RET 0xFFFFFFFF

#define AHCI_MMIO_VIRT_BASE 0xFFFFA00000000000ULL

#define BOUND_WAIT_STEP 10        // time between checks out of the total unit bound wait
#define BOUND_WAIT_UNIT_TOT 50    // total wait time in ms
#define BOUND_WAIT_DOUBLE_TOT 100

#pragma endregion

// AHCI HBA controller state
static volatile HBA_MEM *abar_mem = NULL;
static uint32_t abar_phys = 0;
static uint32_t max_ports = 0;
static uint32_t num_cmd_slots = 0;
static uint32_t implemented_ports = 0;

typedef bool (*ahci_wait_condition)(void *ctx);

typedef struct {
	volatile uint32_t *reg;
	uint32_t mask;
} ahci_reg_mask_ctx_t;

typedef struct {
	uint64_t clb_phys;
	void    *clb_virt;
	uint64_t fb_phys;
	void    *fb_virt;
	uint64_t ct_slab_phys;
	void    *ct_slab_virt;
	uint32_t ct_stride;
	uint32_t slots;
} port_state_t;

static port_state_t ahci_ports[NUM_PORTS];
static uint64_t ahci_dma_virt_cur_port = 0; // initialized in init_AHCI() after ABAR span

// Check device type
static int check_type(volatile HBA_PORT *port) {
	uint32_t ssts = port->ssts;

	uint8_t ipm = (ssts >> 8) & 0x0F;
	uint8_t det = ssts & 0x0F;

	if (det != HBA_PORT_DET_PRESENT) // Check drive status
		return AHCI_DEV_NULL;
	if (ipm != HBA_PORT_IPM_ACTIVE)
		return AHCI_DEV_NULL;

	switch (port->sig) {
	case SATA_SIG_ATAPI:
		return AHCI_DEV_SATAPI;
	case SATA_SIG_SEMB:
		return AHCI_DEV_SEMB;
	case SATA_SIG_PM:
		return AHCI_DEV_PM;
	default:
		return AHCI_DEV_SATA;
	}
}

static bool bwait(ahci_wait_condition cond, void *ctx,
                  uint32_t step_ms, uint32_t max_steps) {
	if (!cond)
		return false;

	if (cond(ctx))
		return true;

	uint32_t step_ticks = MILLISEC_TO_TICKS(step_ms);
	if (step_ticks == 0)
		step_ticks = 1;

	for (uint32_t i = 0; i < max_steps; i++) {
		timer_wait_t(step_ticks);
		if (cond(ctx))
			return true;
	}

	return cond(ctx);
}

// Returns true once ALL masked bits are cleared (0)
static bool bits_cleared(void *arg) {
	ahci_reg_mask_ctx_t *ctx = (ahci_reg_mask_ctx_t *)arg;
	return ((*ctx->reg) & ctx->mask) == 0;
}

// Returns true once ANY masked bit is set (non-zero)
static bool bits_set(void *arg) {
	ahci_reg_mask_ctx_t *ctx = (ahci_reg_mask_ctx_t *)arg;
	return ((*ctx->reg) & ctx->mask) != 0;
}

// Checks per port if port is present and active, and if so returns its type
static void probe_ports(volatile HBA_MEM *abar) {
	if (!abar)
		return;

	// Search disk in implemented ports
	uint32_t pi = abar->pi;
	int i = 0;
	while (i < 32 && i < (int)max_ports) {
		if (pi & 1u) {
			int dt = check_type(&abar->ports[i]);
			switch (dt) {
			case AHCI_DEV_SATA:
				debug_print_hex("[AHCI]:SATA drive found at port ", (uint64_t)i);
				break;
			case AHCI_DEV_SATAPI:
				debug_print_hex("[AHCI]:SATAPI drive found at port ", (uint64_t)i);
				break;
			case AHCI_DEV_SEMB:
				debug_print_hex("[AHCI]:SEMB drive found at port ", (uint64_t)i);
				break;
			case AHCI_DEV_PM:
				debug_print_hex("[AHCI]:PM drive found at port ", (uint64_t)i);
				break;
			default:
				debug_print_hex("[AHCI]:No drive found at port ", (uint64_t)i);
				break;
			}
		}

		pi >>= 1;
		i++;
	}
}

static bool stop_port(volatile HBA_PORT *port, int port_idx) {
	// Clear ST (bit 0: command list processing) and FRE (bit 4: FIS receive)
	port->cmd &= ~(HBA_PxCMD_ST | HBA_PxCMD_FRE);

	// Wait for CR (bit 15) and FR (bit 14) to clear
	ahci_reg_mask_ctx_t stop_ctx = {
		.reg  = &port->cmd,
		.mask = (HBA_PxCMD_CR | HBA_PxCMD_FR)
	};

	if (!bwait(bits_cleared, &stop_ctx, BOUND_WAIT_STEP, BOUND_WAIT_UNIT_TOT)) {
		debug_print_hex("[WARNING]: Port CMD engine failed to stop, port ", (uint64_t)port_idx);
		debug_print_hex("[WARNING]: PxCMD value: ", port->cmd);
		return false;
	}

	return true;
}

// dma mapper: maps physical DMA pages into a dedicated uncacheable VA range
static void *dma_mapper(uint64_t phys_start, uint64_t b_len) {
	uint64_t phys_start_aligned = FLOOR(phys_start, (uint64_t)PAGE_SIZE);
	uint64_t phys_off = phys_start - phys_start_aligned;

	uint64_t pg_count = CEIL(phys_off + b_len, (uint64_t)PAGE_SIZE) / PAGE_SIZE;
	if (pg_count < 1)
		pg_count = 1;

	uint64_t virt_start = ahci_dma_virt_cur_port;

	for (uint64_t i = 0; i < pg_count; i++) {
		int is_space_reserved = vmm_map_page(
			vmm_get_kernel_context(),
			virt_start + (i * PAGE_SIZE),
			phys_start_aligned + (i * PAGE_SIZE),
			VMM_FLAGS_KERNEL_MMIO | vmm_nx_flag()
		);
		if (is_space_reserved != 0)
			KPANIC(NULL, "ahci: failed to reserve memory for port dma");
	}

	ahci_dma_virt_cur_port += (pg_count * PAGE_SIZE);
	return (void *)(virt_start + phys_off);
}

static void setup_port_dma(volatile HBA_PORT *port, int idx) {
	if (!port || idx < 0 || idx >= NUM_PORTS)
		KPANIC(NULL, "ahci: invalid port or index in setup_port_dma");

	port_state_t *state = &ahci_ports[idx];

	uint32_t slots = CLAMP(num_cmd_slots, 1u, 32u);

	// Command List: 32 slots, 32 bytes per slot header = ~1kb so 1 pg
	uint64_t clb_phys = pmm_alloc();
	if (!clb_phys)
		KPANIC(NULL, "ahci: failed to allocate CLB frame");

	uint64_t clb_bytes = 32ULL * (uint64_t)sizeof(HBA_CMD_HEADER);
	void *clb_virt = dma_mapper(clb_phys, clb_bytes);
	memset(clb_virt, 0, PAGE_SIZE);

	state->clb_phys = clb_phys;
	state->clb_virt = clb_virt;
	state->slots    = slots;

	port->clb  = (uint32_t)(clb_phys & 0xFFFFFFFFULL);
	port->clbu = (uint32_t)(clb_phys >> 32);

	// Received FIS
	uint64_t fb_phys = pmm_alloc();
	if (!fb_phys)
		KPANIC(NULL, "ahci: failed to allocate FB frame");

	void *fb_virt = dma_mapper(fb_phys, (uint64_t)sizeof(HBA_FIS));
	memset(fb_virt, 0, PAGE_SIZE);

	state->fb_phys = fb_phys;
	state->fb_virt = fb_virt;

	port->fb  = (uint32_t)(fb_phys & 0xFFFFFFFFULL);
	port->fbu = (uint32_t)(fb_phys >> 32);

	// Per-slot Command Tables
	state->ct_stride = (uint32_t)PAGE_SIZE;
	HBA_CMD_HEADER *cmd_list = (HBA_CMD_HEADER *)clb_virt;

	for (uint32_t s = 0; s < slots; s++) {
		uint64_t ct_phys = pmm_alloc();
		if (!ct_phys)
			KPANIC(NULL, "ahci: failed to allocate command table frame");

		void *ct_virt = dma_mapper(ct_phys, (uint64_t)PAGE_SIZE);
		memset(ct_virt, 0, PAGE_SIZE);

		if (s == 0) {
			state->ct_slab_phys = ct_phys;
			state->ct_slab_virt = ct_virt;
		}

		cmd_list[s].ctba  = (uint32_t)(ct_phys & 0xFFFFFFFFULL);
		cmd_list[s].ctbau = (uint32_t)(ct_phys >> 32);
	}
}

static ATA_identify(volatile HBA_PORT *port, int idx) {
	uint64_t *dst_buff = pmm_alloc();
	memset(dst_buff, 0, PAGE_SIZE);
	

}

static void init_ports(volatile HBA_MEM *abar) {
	if (!abar)
		return;

	uint32_t pi = abar->pi;
	int i = 0;
	while (i < 32 && i < (int)max_ports) {
		if (pi & 1u) {
			volatile HBA_PORT *port = &abar->ports[i];
			if (stop_port(port, i)) {
				setup_port_dma(port, i);

				port->serr = 0xFFFFFFFFu;
				port->is   = 0xFFFFFFFFu;

				port->cmd |= HBA_PxCMD_FRE;

				ahci_reg_mask_ctx_t tfd_ctx = {
					.reg  = &port->tfd,
					.mask = (ATA_DEV_BUSY | ATA_DEV_DRQ)
				};
				if (!bwait(bits_cleared, &tfd_ctx, BOUND_WAIT_STEP, BOUND_WAIT_UNIT_TOT)) {
					debug_print_hex("[WARNING]: TFD busy before ST on port ", (uint64_t)i);
				}

				port->ie = HBA_PxIE_DHRE | HBA_PxIE_PSE | HBA_PxIE_DSE |
				           HBA_PxIS_TFES | HBA_PxIE_HBFE;

				ATA_identify(port, i);
			}
		}

		pi >>= 1;
		i++;
	}

	abar->ghc |= HBA_GHC_IE;
}

static uint32_t pci_read_32(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset) {
	uint32_t addr = (1u << 31) |
	                (uint32_t)(bus << 16) |
	                (uint32_t)(device << 11) |
	                (uint32_t)(func << 8) |
	                (offset & 0xFC);
	outl(PCI_ADDR, addr);
	return inl(PCI_DATA);
}

static void pci_write_32(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset, uint32_t val) {
	uint32_t addr = (1u << 31) |
	                (uint32_t)(bus << 16) |
	                (uint32_t)(device << 11) |
	                (uint32_t)(func << 8) |
	                (offset & 0xFC);

	outl(PCI_ADDR, addr);
	outl(PCI_DATA, val);
}

void init_AHCI(void) {
	// Step 1 & 2: Find AHCI controller via PCI and read BAR5 (ABAR)
	uint32_t barf = 0;
	for (int i = 0; i < 256; i++) {
		uint32_t dev_confirm;
		uint32_t class;
		for (int j = 0; j < 32; j++) {
			for (int k = 0x00; k < 0x08; k++) {
				dev_confirm = pci_read_32(i, j, k, 0x00);
				if (k == 0 && ((dev_confirm == NO_DEVICE_RET) ||
				    (dev_confirm == NO_DEVICE_VENDOR_PORT))) {
					break;
				}
				class = pci_read_32(i, j, k, 0x08);
				if (((class >> 24) & 0xFF) == PCI_CLASS_MASS_STORAGE &&
				    ((class >> 16) & 0xFF) == PCI_SUBCLASS_SATA &&
				    ((class >> 8) & 0xFF) == PCI_PROGIF_AHCI) {
					barf = pci_read_32(i, j, k, PCI_REG_BAR5);
					uint32_t pci_ctrl_output = (pci_read_32(i, j, k, 0x04) | 0x0006u) & ~0x0400u;
					pci_write_32(i, j, k, 0x04, pci_ctrl_output);
					goto found;
				}
			}
		}
	}

found:
	if (barf == 0)
		KPANIC(NULL, "ahci: no controller or invalid BARF");
	barf &= ~0xFu;
	abar_phys = barf;
	debug_print_hex("[AHCI]:Found ABAR ", abar_phys);

	// Step 3: Map ABAR MMIO pages as uncacheable
	uint64_t abar_phys_page = (uint64_t)abar_phys & ~0xFFFULL;
	uint64_t abar_page_off  = (uint64_t)abar_phys & 0xFFFULL;
	uint64_t abar_sp        = abar_page_off + (uint64_t)sizeof(HBA_MEM);
	uint64_t abar_pages     = (abar_sp + PAGE_SIZE - 1ULL) / PAGE_SIZE;

	for (uint64_t i = 0; i < abar_pages; i++) {
		int is_abar_reserved = vmm_map_page(
			vmm_get_kernel_context(),
			AHCI_MMIO_VIRT_BASE + (i * PAGE_SIZE),
			abar_phys_page + (i * PAGE_SIZE),
			VMM_FLAGS_KERNEL_MMIO | vmm_nx_flag()
		);
		if (is_abar_reserved != 0)
			KPANIC(NULL, "ahci: failed to reserve memory for abar");
	}

	abar_mem = (volatile HBA_MEM *)(AHCI_MMIO_VIRT_BASE + abar_page_off);

	// Pack DMA virtual cursor immediately after ABAR + 1 guard page
	ahci_dma_virt_cur_port = AHCI_MMIO_VIRT_BASE + ((abar_pages + 1ULL) * PAGE_SIZE);

	// Step 4: BIOS/OS handoff (if CAP2.BOH is supported)
	if ((abar_mem->cap2 & 0x1u) != 0) {
		abar_mem->bohc |= 0x2u; // Request OOS
		if ((abar_mem->bohc & 0x1u) != 0) {
			ahci_reg_mask_ctx_t bos_ctx = { .reg = &abar_mem->bohc, .mask = 0x1u };
			if (bwait(bits_cleared, &bos_ctx, BOUND_WAIT_STEP, BOUND_WAIT_UNIT_TOT)) {
				ahci_reg_mask_ctx_t bb_ctx = { .reg = &abar_mem->bohc, .mask = 0x8u };
				if (!bwait(bits_cleared, &bb_ctx, BOUND_WAIT_STEP, BOUND_WAIT_UNIT_TOT)) {
					debug_print_hex("[WARNING]: BB NOT CLEAR, BOHC currently set to: ", abar_mem->bohc);
				}
			} else {
				debug_print_hex("[WARNING]: BOS NOT CLEAR, BOHC currently set to: ", abar_mem->bohc);
			}
		}
	}

	// Step 5: Enable AHCI mode, reset HBA, and re-assert AE
	abar_mem->ghc |= (1u << 31);
	abar_mem->ghc |= 1u;

	ahci_reg_mask_ctx_t hr_ctx = { .reg = &abar_mem->ghc, .mask = 0x1u };
	if (!bwait(bits_cleared, &hr_ctx, BOUND_WAIT_STEP, BOUND_WAIT_DOUBLE_TOT)) {
		debug_print_hex("[WARNING]: HBA RESET (HR) DID NOT CLEAR, GHC currently set to: ", abar_mem->ghc);
	}

	abar_mem->ghc |= (1u << 31);

	//irq_assign_handler(3, ahci_interrupt_handler); // step 5.5: register an irq handler

	uint32_t cap = abar_mem->cap;
	uint32_t cap2 = abar_mem->cap2;

	// Step 6: Cache capabilities and probe implemented ports
	max_ports = (cap & 0x1Fu) + 1u;
	num_cmd_slots = ((cap >> 8) & 0x1Fu) + 1u;
	implemented_ports = abar_mem->pi;

	bool support_64dma = (cap & (1u << 31)) != 0;
	bool support_ncq = (cap & (1u << 30)) != 0;
	bool support_boh = (cap2 & 1u) != 0;
	(void)support_64dma;
	(void)support_ncq;
	(void)support_boh;

	probe_ports(abar_mem);
	init_ports(abar_mem);
}