/*
 * ahci.c - AHCI controller initialization, DMA management, IRQ, and block I/O
 * By AtlasTrooper
 */

#include "ahci.h"

#pragma region AHCI_DEFS

/* Port / command slot counts */
#define AHCI_NUM_PORTS          32u
#define AHCI_NUM_TABLES         32u

/* PCI configuration space constants */
#define PCI_ADDR                0xCF8u
#define PCI_DATA                0xCFCu
#define PCI_REG_CMD             0x04u
#define PCI_REG_CLASS           0x08u
#define PCI_REG_BAR5            0x24u
#define PCI_REG_IRQ             0x3Cu
#define PCI_CMD_MEM_MASTER      0x0006u
#define PCI_CMD_INT_DISABLE     0x0400u
#define PCI_CLASS_MASS_STORAGE  0x01u
#define PCI_SUBCLASS_SATA       0x06u
#define PCI_PROGIF_AHCI         0x01u
#define PCI_NO_DEV_VENDOR_PORT  0xFFFFu
#define PCI_NO_DEV_RET          0xFFFFFFFFu

/* MMIO & DMA layout */
#define AHCI_MMIO_VIRT_BASE     0xFFFFA00000000000ULL
#define AHCI_SECTOR_SIZE        512u
#define AHCI_PRDT_MAX_BYTES     (4u * 1024u * 1024u) /* 22-bit DBC stores byte_count - 1 */
#define AHCI_CMD_TBL_SIZE       4096u               /* matches PAGE_SIZE in setup_port_dma */
#define AHCI_CMD_TBL_HDR_SIZE   0x80u               /* cfis[64] + acmd[16] + rsv[48] */
#define AHCI_MAX_PRDT_ENTRIES   ((AHCI_CMD_TBL_SIZE - AHCI_CMD_TBL_HDR_SIZE) / sizeof(HBA_PRDT_ENTRY))
#define AHCI_LBA48_MAX          0x0000FFFFFFFFFFFFULL
#define AHCI_LBA_MODE           (1u << 6)
#define AHCI_LBA48_MAX_COUNT    0xFFFFu

/* Polling & timeout tuning */
#define BOUND_WAIT_STEP         10u
#define BOUND_WAIT_UNIT_TOT     50u
#define BOUND_WAIT_DOUBLE_TOT   100u
#define IDENTIFY_WAIT_STEP_MS   1u
#define IDENTIFY_WAIT_STEPS     2000u
#define AHCI_RW_WAIT_STEP_MS    1u
#define AHCI_RW_WAIT_STEPS      5000u

/* Fatal/error PxIS mask (replaces raw bit literals) */
#define AHCI_PX_IS_ERR          (HBA_PxIS_TFES | HBA_PxIS_HBFS | HBA_PxIS_HBDS | HBA_PxIS_IFS)

#pragma endregion

static volatile HBA_MEM *abar_mem = NULL;
static uint32_t abar_phys = 0;
static uint32_t max_ports = 0;
static uint32_t num_cmd_slots = 0;

typedef bool (*ahci_wait_condition)(void *ctx);

typedef struct {
	volatile uint32_t *reg;
	uint32_t mask;
} ahci_reg_mask_ctx_t;

typedef struct {
	volatile uint32_t *done;
	volatile uint32_t *err;
	volatile uint32_t *ci;
	volatile uint32_t *completed_mask;
	uint32_t slot_mask;
} ahci_cmd_wait_ctx_t;

typedef struct {
	uint64_t clb_phys;
	void    *clb_virt;
	uint64_t fb_phys;
	void    *fb_virt;
	uint64_t ct_phys[AHCI_NUM_TABLES];
	void    *ct_virt[AHCI_NUM_TABLES];
	uint32_t ct_stride;
	uint32_t slots;

	uint32_t pending_mask;
	volatile uint32_t completed_mask;
	volatile uint32_t irq_done;
	volatile uint32_t irq_err;
	volatile uint32_t irq_tfd;
} port_state_t;

static port_state_t ahci_ports[AHCI_NUM_PORTS];
static uint64_t ahci_dma_virt_cur_port = 0;

/* Classifies the attached device on `port` from SSTS presence/IPM and PxSIG. */
static int check_type(volatile HBA_PORT *port) {
	uint32_t ssts = port->ssts;
	uint8_t ipm = (ssts >> 8) & 0x0Fu;
	uint8_t det = ssts & 0x0Fu;

	if (det != HBA_PORT_DET_PRESENT || ipm != HBA_PORT_IPM_ACTIVE)
		return AHCI_DEV_NULL;

	switch (port->sig) {
	case SATA_SIG_ATAPI: return AHCI_DEV_SATAPI;
	case SATA_SIG_SEMB:  return AHCI_DEV_SEMB;
	case SATA_SIG_PM:    return AHCI_DEV_PM;
	default:             return AHCI_DEV_SATA;
	}
}

/* Logs the detected device type for `port_idx` over debug output. */
static void log_port_device(int port_idx, int dev_type) {
	const char *msg = "[AHCI]:No drive found at port ";
	switch (dev_type) {
	case AHCI_DEV_SATA:   msg = "[AHCI]:SATA drive found at port ";   break;
	case AHCI_DEV_SATAPI: msg = "[AHCI]:SATAPI drive found at port "; break;
	case AHCI_DEV_SEMB:   msg = "[AHCI]:SEMB drive found at port ";   break;
	case AHCI_DEV_PM:     msg = "[AHCI]:PM drive found at port ";     break;
	default: break;
	}
	debug_print_hex(msg, (uint64_t)port_idx);
}

/* Polls `cond(ctx)` with tick-based sleeps up to `max_steps` iterations. */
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

/* Wait predicate returning true once all bits in `ctx->mask` clear in `ctx->reg`. */
static bool bits_cleared(void *arg) {
	ahci_reg_mask_ctx_t *ctx = (ahci_reg_mask_ctx_t *)arg;
	return ((*ctx->reg) & ctx->mask) == 0;
}

/* Wait predicate returning true when a command slot errors, completes, or clears CI. */
static bool cmd_slot_finished(void *arg) {
	ahci_cmd_wait_ctx_t *ctx = (ahci_cmd_wait_ctx_t *)arg;
	if (*ctx->err != 0)
		return true;
	if ((*ctx->completed_mask & ctx->slot_mask) != 0)
		return true;
	if ((*ctx->ci & ctx->slot_mask) == 0)
		return true;
	return *ctx->done != 0;
}

/* Stops a port's command and FIS engines and waits for CR/FR to clear. */
static bool stop_port(volatile HBA_PORT *port, int port_idx) {
	port->cmd &= ~(HBA_PxCMD_ST | HBA_PxCMD_FRE);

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

/* Maps a physical DMA span into the driver's MMIO/DMA virtual address window. */
static void *dma_mapper(uint64_t phys_start, uint64_t b_len) {
	uint64_t phys_start_aligned = FLOOR(phys_start, (uint64_t)PAGE_SIZE);
	uint64_t phys_off = phys_start - phys_start_aligned;

	uint64_t pg_count = CEIL(phys_off + b_len, (uint64_t)PAGE_SIZE) / PAGE_SIZE;
	if (pg_count < 1)
		pg_count = 1;

	uint64_t virt_start = ahci_dma_virt_cur_port;
	for (uint64_t i = 0; i < pg_count; i++) {
		int rc = vmm_map_page(
			vmm_get_kernel_context(),
			virt_start + (i * PAGE_SIZE),
			phys_start_aligned + (i * PAGE_SIZE),
			VMM_FLAGS_KERNEL_MMIO | vmm_nx_flag()
		);
		if (rc != 0)
			KPANIC(NULL, "ahci: failed to reserve memory for port dma");
	}

	ahci_dma_virt_cur_port += (pg_count * PAGE_SIZE);
	return (void *)(virt_start + phys_off);
}

/* Allocates one physical page, maps it for DMA, zeroes it, and outputs phys/virt. */
static void map_dma_region(uint64_t bytes, uint64_t *out_phys, void **out_virt, const char *err_msg) {
	uint64_t phys = pmm_alloc();
	if (!phys) KPANIC(NULL, "%s", err_msg);

	void *virt = dma_mapper(phys, bytes);
	uint64_t zero_len = (bytes > PAGE_SIZE) ? PAGE_SIZE : bytes;
	memset(virt, 0, zero_len);

	*out_phys = phys;
	*out_virt = virt;
}

/* Allocates and programs CLB, FB, and per-slot Command Tables for a port. */
static void setup_port_dma(volatile HBA_PORT *port, int idx) {
	if (!port || idx < 0 || idx >= (int)AHCI_NUM_PORTS)
		KPANIC(NULL, "ahci: invalid port or index in setup_port_dma");

	port_state_t *state = &ahci_ports[idx];
	uint32_t slots = CLAMP(num_cmd_slots, 1u, AHCI_NUM_TABLES);

	map_dma_region(32ULL * sizeof(HBA_CMD_HEADER), &state->clb_phys, &state->clb_virt,
	               "ahci: failed to allocate CLB frame");
	state->slots = slots;
	port->clb  = (uint32_t)(state->clb_phys & 0xFFFFFFFFULL);
	port->clbu = (uint32_t)(state->clb_phys >> 32);

	map_dma_region(sizeof(HBA_FIS), &state->fb_phys, &state->fb_virt,
	               "ahci: failed to allocate FB frame");
	port->fb  = (uint32_t)(state->fb_phys & 0xFFFFFFFFULL);
	port->fbu = (uint32_t)(state->fb_phys >> 32);

	state->ct_stride = (uint32_t)PAGE_SIZE;
	HBA_CMD_HEADER *cmd_list = (HBA_CMD_HEADER *)state->clb_virt;

	for (uint32_t s = 0; s < slots; s++) {
		uint64_t ct_phys = 0;
		void *ct_virt = NULL;
		map_dma_region(AHCI_CMD_TBL_SIZE, &ct_phys, &ct_virt,
		               "ahci: failed to allocate command table frame");

		state->ct_phys[s] = ct_phys;
		state->ct_virt[s] = ct_virt;

		cmd_list[s].ctba  = (uint32_t)(ct_phys & 0xFFFFFFFFULL);
		cmd_list[s].ctbau = (uint32_t)(ct_phys >> 32);
	}
}

/* Issues ATA IDENTIFY on slot 0 and copies the 256-word response into `out`. */
static int ATA_identify(int idx, uint16_t *out) {
	if (!abar_mem || idx < 0 || idx >= (int)AHCI_NUM_PORTS || !out)
		return -1;

	volatile HBA_PORT *port = &abar_mem->ports[idx];
	port_state_t *state = &ahci_ports[idx];
	if (!state->clb_virt || !state->ct_virt[0])
		return -1;

	if ((port->ci & 1u) != 0 || (port->tfd & (ATA_DEV_BUSY | ATA_DEV_DRQ)) != 0)
		return -2;

	uint64_t buf_phys = pmm_alloc();
	if (!buf_phys)
		return -3;

	uint16_t *buf_virt = (uint16_t *)dma_mapper(buf_phys, AHCI_SECTOR_SIZE);
	memset(buf_virt, 0, PAGE_SIZE);

	HBA_CMD_TBL *tbl = (HBA_CMD_TBL *)state->ct_virt[0];
	memset(tbl, 0, AHCI_CMD_TBL_SIZE);

	FIS_REG_H2D *cfis = (FIS_REG_H2D *)tbl->cfis;
	cfis->fis_type = FIS_TYPE_REG_H2D;
	cfis->pmport   = 0;
	cfis->c        = 1;
	cfis->command  = ATA_CMD_IDENTIFY;
	cfis->device   = 0;

	HBA_PRDT_ENTRY *prdt = &tbl->prdt_entry[0];
	prdt->dba  = (uint32_t)(buf_phys & 0xFFFFFFFFULL);
	prdt->dbau = (uint32_t)(buf_phys >> 32);
	prdt->dbc  = AHCI_SECTOR_SIZE - 1u;
	prdt->i    = 1u;

	HBA_CMD_HEADER *hdr = &((HBA_CMD_HEADER *)state->clb_virt)[0];
	memset(hdr, 0, sizeof(*hdr));
	hdr->cfl   = sizeof(FIS_REG_H2D) / sizeof(uint32_t);
	hdr->w     = 0;
	hdr->prdtl = 1;
	hdr->ctba  = (uint32_t)(state->ct_phys[0] & 0xFFFFFFFFULL);
	hdr->ctbau = (uint32_t)(state->ct_phys[0] >> 32);

	const uint32_t slot = 0;
	const uint32_t mask = (1u << slot);

	state->pending_mask   |= mask;
	state->completed_mask &= ~mask;
	state->irq_done        = 0;
	state->irq_err         = 0;
	state->irq_tfd         = 0;

	port->serr = port->serr;
	port->is   = port->is;
	__asm__ volatile("" ::: "memory");
	port->ci = mask;

	ahci_cmd_wait_ctx_t wait_ctx = {
		.done           = &state->irq_done,
		.err            = &state->irq_err,
		.ci             = &port->ci,
		.completed_mask = &state->completed_mask,
		.slot_mask      = mask,
	};

	if (!bwait(cmd_slot_finished, &wait_ctx, IDENTIFY_WAIT_STEP_MS, IDENTIFY_WAIT_STEPS)) {
		state->pending_mask &= ~mask;
		return -4;
	}

	if (state->irq_err != 0 || (port->tfd & ATA_DEV_ERR) != 0) {
		state->pending_mask &= ~mask;
		return -5;
	}

	for (int i = 0; i < 256; i++)
		out[i] = buf_virt[i];

	return 0;
}

/* Probes implemented ports, configures DMA/IRQs, starts engines, and identifies SATA drives. */
static void init_ports(volatile HBA_MEM *abar) {
	if (!abar)
		return;

	uint32_t pi = abar->pi;
	for (int i = 0; i < (int)AHCI_NUM_PORTS && i < (int)max_ports; i++, pi >>= 1) {
		if (!(pi & 1u))
			continue;

		volatile HBA_PORT *port = &abar->ports[i];
		int dev_type = check_type(port);
		log_port_device(i, dev_type);

		if (!stop_port(port, i))
			continue;

		setup_port_dma(port, i);

		port->serr = 0xFFFFFFFFu;
		port->is   = 0xFFFFFFFFu;
		port->cmd |= HBA_PxCMD_FRE;

		ahci_reg_mask_ctx_t tfd_ctx = {
			.reg  = &port->tfd,
			.mask = (ATA_DEV_BUSY | ATA_DEV_DRQ)
		};
		if (!bwait(bits_cleared, &tfd_ctx, BOUND_WAIT_STEP, BOUND_WAIT_UNIT_TOT))
			debug_print_hex("[WARNING]: TFD busy before ST on port ", (uint64_t)i);

		port->ie = HBA_PxIE_DHRE | HBA_PxIE_PSE | HBA_PxIE_DSE |
		           HBA_PxIE_DPE | HBA_PxIE_HBFE | HBA_PxIS_TFES;
		port->cmd |= HBA_PxCMD_ST;

		if (dev_type == AHCI_DEV_SATA) {
			uint16_t identify_data[256];
			int rc = ATA_identify(i, identify_data);
			if (rc != 0)
				debug_print_hex("[WARNING]: IDENTIFY failed on port ", (uint64_t)i);
		}
	}

	abar->ghc |= HBA_GHC_IE;
}

/* Builds a Type 1 PCI configuration space address dword. */
static uint32_t pci_addr(uint8_t bus, uint8_t dev, uint8_t func, uint8_t offset) {
	return (1u << 31) | ((uint32_t)bus << 16) |
	       ((uint32_t)dev << 11) | ((uint32_t)func << 8) |
	       (offset & 0xFCu);
}

/* Reads a 32-bit value from PCI configuration space. */
static uint32_t pci_read_32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t offset) {
	outl(PCI_ADDR, pci_addr(bus, dev, func, offset));
	return inl(PCI_DATA);
}

/* Writes a 32-bit value to PCI configuration space. */
static void pci_write_32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t offset, uint32_t val) {
	outl(PCI_ADDR, pci_addr(bus, dev, func, offset));
	outl(PCI_DATA, val);
}

/* Allocates the first free command slot not busy in CI, SACT, or pending_mask. */
static int ahci_alloc_slot(volatile HBA_PORT *port, const port_state_t *state) {
	uint32_t busy = port->ci | port->sact | state->pending_mask;
	uint32_t lim = (state->slots < AHCI_NUM_TABLES) ? state->slots : AHCI_NUM_TABLES;

	for (uint32_t s = 0; s < lim; s++) {
		if ((busy & (1u << s)) == 0)
			return (int)s;
	}
	return -1;
}

/* Recovers a port after timeout or error by stopping engines, clearing state, and restarting. */
static void ahci_recover_port(volatile HBA_PORT *port, port_state_t *state, int port_idx, uint32_t slot_mask) {
	stop_port(port, port_idx);
	port->serr = port->serr;
	port->is   = port->is;
	state->pending_mask &= ~slot_mask;
	state->completed_mask |= slot_mask;
	port->cmd |= HBA_PxCMD_FRE;
	port->cmd |= HBA_PxCMD_ST;
}

/* Interrupt service routine: drains port errors/status and updates slot completion masks. */
void ahci_irq_handler(system_state *sys) {
	(void)sys;

	if (!abar_mem)
		return;

	uint32_t hba_is = abar_mem->is;
	if (hba_is == 0)
		return;

	uint32_t serv = 0;

	for (int p = 0; p < (int)AHCI_NUM_PORTS && p < (int)max_ports; p++) {
		if ((hba_is & (1u << p)) == 0)
			continue;

		volatile HBA_PORT *port = &abar_mem->ports[p];
		port_state_t *state = &ahci_ports[p];

		uint32_t px_is = port->is;
		uint32_t serr  = port->serr;
		uint32_t ci    = port->ci;

		if (serr != 0)
			port->serr = serr;

		if (px_is & AHCI_PX_IS_ERR) {
			state->irq_err |= px_is;
			state->irq_tfd = port->tfd;
			state->completed_mask |= state->pending_mask;
			state->pending_mask = 0;
			state->irq_done = 1;
		} else {
			uint32_t comp = state->pending_mask & ~ci;
			if (comp != 0) {
				state->completed_mask |= comp;
				state->pending_mask &= ~comp;
			}

			if (state->pending_mask == 0 &&
			    (px_is & (HBA_PxIS_DHRS | HBA_PxIS_DPS))) {
				state->irq_done = 1;
			}
		}

		port->is = px_is;
		serv |= (1u << p);
	}

	abar_mem->is = serv;
}

/* Executes an LBA48 DMA read (`w == false`) or write (`w == true`) on `pidx`. */
static int ahci_rw_sectors(int pidx, uint64_t lba,
                           uint32_t count, uint64_t buf_phys, bool w) {
	if (!abar_mem || pidx < 0 || pidx >= (int)AHCI_NUM_PORTS ||
	    lba > AHCI_LBA48_MAX || count == 0 || count > AHCI_LBA48_MAX_COUNT)
		return -1;

	volatile HBA_PORT *port = &abar_mem->ports[pidx];
	port_state_t *state = &ahci_ports[pidx];

	if (!state->clb_virt)
		return -1;

	int slot = ahci_alloc_slot(port, state);
	if (slot < 0)
		return -2;

	uint64_t ttbc = (uint64_t)count * AHCI_SECTOR_SIZE;
	uint32_t prdt_count = (uint32_t)((ttbc + AHCI_PRDT_MAX_BYTES - 1ULL) / AHCI_PRDT_MAX_BYTES);
	if (prdt_count == 0 || prdt_count > AHCI_MAX_PRDT_ENTRIES)
		return -1;

	HBA_CMD_TBL *cmdtbl = (HBA_CMD_TBL *)state->ct_virt[slot];
	if (!cmdtbl)
		return -1;

	memset(cmdtbl, 0, AHCI_CMD_TBL_SIZE);

	uint64_t remaining_dt_bc = ttbc;
	uint64_t cur_phys = buf_phys;

	for (uint32_t r = 0; r < prdt_count; r++) {
		uint64_t chunk = MIN(remaining_dt_bc, (uint64_t)AHCI_PRDT_MAX_BYTES);

		HBA_PRDT_ENTRY *prdt = &cmdtbl->prdt_entry[r];
		prdt->dba  = (uint32_t)(cur_phys & 0xFFFFFFFFULL);
		prdt->dbau = (uint32_t)(cur_phys >> 32);
		prdt->dbc  = (uint32_t)(chunk - 1u);
		prdt->i    = (r == prdt_count - 1u) ? 1u : 0u;

		cur_phys += chunk;
		remaining_dt_bc -= chunk;
	}

	FIS_REG_H2D *fis = (FIS_REG_H2D *)cmdtbl->cfis;
	fis->fis_type = FIS_TYPE_REG_H2D;
	fis->pmport   = 0;
	fis->c        = 1;
	fis->device   = AHCI_LBA_MODE;
	fis->command  = w ? ATA_CMD_WRITE_DMA_EX : ATA_CMD_READ_DMA_EX;
	fis->lba0     = (uint8_t)(lba & 0xFFu);
	fis->lba1     = (uint8_t)((lba >> 8) & 0xFFu);
	fis->lba2     = (uint8_t)((lba >> 16) & 0xFFu);
	fis->lba3     = (uint8_t)((lba >> 24) & 0xFFu);
	fis->lba4     = (uint8_t)((lba >> 32) & 0xFFu);
	fis->lba5     = (uint8_t)((lba >> 40) & 0xFFu);
	fis->countl   = (uint8_t)(count & 0xFFu);
	fis->counth   = (uint8_t)((count >> 8) & 0xFFu);

	HBA_CMD_HEADER *head = &((HBA_CMD_HEADER *)state->clb_virt)[slot];
	memset(head, 0, sizeof(*head));
	head->cfl   = sizeof(FIS_REG_H2D) / sizeof(uint32_t);
	head->w     = w ? 1u : 0u;
	head->prdtl = (uint16_t)prdt_count;
	head->prdbc = 0;
	head->ctba  = (uint32_t)(state->ct_phys[slot] & 0xFFFFFFFFULL);
	head->ctbau = (uint32_t)(state->ct_phys[slot] >> 32);

	const uint32_t mask = (1u << slot);

	state->pending_mask   |= mask;
	state->completed_mask &= ~mask;
	state->irq_done        = 0;
	state->irq_err         = 0;
	state->irq_tfd         = 0;

	port->serr = port->serr;
	port->is   = port->is;
	__asm__ volatile("" ::: "memory");
	port->ci = mask;

	ahci_cmd_wait_ctx_t wait_ctx = {
		.done           = &state->irq_done,
		.err            = &state->irq_err,
		.ci             = &port->ci,
		.completed_mask = &state->completed_mask,
		.slot_mask      = mask,
	};

	if (!bwait(cmd_slot_finished, &wait_ctx, AHCI_RW_WAIT_STEP_MS, AHCI_RW_WAIT_STEPS)) {
		ahci_recover_port(port, state, pidx, mask);
		return -4;
	}

	if (state->irq_err != 0 || (port->tfd & ATA_DEV_ERR) != 0) {
		ahci_recover_port(port, state, pidx, mask);
		return -5;
	}

	return 0;
}

static void sector_hex_debug_print(int pidx, uint64_t lba) {
	uint64_t bp_phys = pmm_alloc();
	uint64_t patt_phys = pmm_alloc();
	uint64_t rb_phys = pmm_alloc();
	if (!bp_phys || !patt_phys || !rb_phys) {
		debug_print("[AHCI-TEST]: OOM\n");
		return;
	}

	uint8_t *bp = (uint8_t *)dma_mapper(bp_phys, AHCI_SECTOR_SIZE);
	uint8_t *patt = (uint8_t *)dma_mapper(patt_phys, AHCI_SECTOR_SIZE);
	uint8_t *rb = (uint8_t *)dma_mapper(rb_phys, AHCI_SECTOR_SIZE);

	memset(bp, 0, AHCI_SECTOR_SIZE);
	memset(patt, 0, AHCI_SECTOR_SIZE);
	memset(rb, 0, AHCI_SECTOR_SIZE);

	int test = ahci_read_sectors(pidx, lba, 1, bp_phys);

	if (test !=0) {debug_print("sector read error");return;} //read error

	memcpy(patt, "Hello World", 12 * sizeof(char));
	memcpy(patt+12, &lba, sizeof(uint64_t));

	test = ahci_write_sectors(pidx, lba, 1, patt_phys);

	debug_print_hex("sector write output: ", (uint64_t)test);
	debug_print_hex("Task file data: ", abar_mem->ports[pidx].tfd);
	debug_print_hex("Serr: ", abar_mem->ports[pidx].serr);

	if(test !=0) return;

	test = ahci_read_sectors(pidx, lba, 1, rb_phys);

	if (test !=0) {debug_print("sector read error");return;} //read error

	int cmp = memcmp(patt, rb, 512);
	debug_print_hex("RES: ", (uint64_t)cmp);

	for(int o = 0; o < 32; o+=16) {
		debug_print_hex("__off__", (uint64_t)o);
		for(int i = 0; i < 16; i++) {
			debug_print_hex(" ", (uint64_t)rb[o+i]);
		}
		debug_print("\n");
	}

	return;
}

/* Discovers the AHCI HBA on PCI, maps ABAR, resets the controller, and brings up ports. */
void init_AHCI(void) {
	uint32_t barf = 0;
	uint8_t ahci_irq_line = 0xFF;
	bool ahci_irq_valid = false;

	for (int bus = 0; bus < 256; bus++) {
		for (int dev = 0; dev < 32; dev++) {
			for (int func = 0; func < 8; func++) {
				uint32_t id = pci_read_32((uint8_t)bus, (uint8_t)dev, (uint8_t)func, 0x00);
				if (func == 0 && (id == PCI_NO_DEV_RET || id == PCI_NO_DEV_VENDOR_PORT))
					break;

				uint32_t cls = pci_read_32((uint8_t)bus, (uint8_t)dev, (uint8_t)func, PCI_REG_CLASS);
				if (((cls >> 24) & 0xFFu) == PCI_CLASS_MASS_STORAGE &&
				    ((cls >> 16) & 0xFFu) == PCI_SUBCLASS_SATA &&
				    ((cls >> 8) & 0xFFu) == PCI_PROGIF_AHCI) {
					barf = pci_read_32((uint8_t)bus, (uint8_t)dev, (uint8_t)func, PCI_REG_BAR5);

					uint32_t irq_cfg = pci_read_32((uint8_t)bus, (uint8_t)dev, (uint8_t)func, PCI_REG_IRQ);
					uint8_t irq_line = (uint8_t)(irq_cfg & 0xFFu);
					if (irq_line < 16u) {
						ahci_irq_line = irq_line;
						ahci_irq_valid = true;
					}

					uint32_t cmd = (pci_read_32((uint8_t)bus, (uint8_t)dev, (uint8_t)func, PCI_REG_CMD) |
					                PCI_CMD_MEM_MASTER) & ~PCI_CMD_INT_DISABLE;
					pci_write_32((uint8_t)bus, (uint8_t)dev, (uint8_t)func, PCI_REG_CMD, cmd);
					goto found;
				}
			}
		}
	}

found:
	if (barf == 0)
		KPANIC(NULL, "ahci: no controller or invalid BARF");

	abar_phys = barf & ~0xFu;
	debug_print_hex("[AHCI]:Found ABAR ", abar_phys);

	uint64_t abar_phys_page = (uint64_t)abar_phys & ~0xFFFULL;
	uint64_t abar_page_off  = (uint64_t)abar_phys & 0xFFFULL;
	uint64_t abar_pages     = (abar_page_off + (uint64_t)sizeof(HBA_MEM) + PAGE_SIZE - 1ULL) / PAGE_SIZE;

	for (uint64_t i = 0; i < abar_pages; i++) {
		int rc = vmm_map_page(
			vmm_get_kernel_context(),
			AHCI_MMIO_VIRT_BASE + (i * PAGE_SIZE),
			abar_phys_page + (i * PAGE_SIZE),
			VMM_FLAGS_KERNEL_MMIO | vmm_nx_flag()
		);
		if (rc != 0)
			KPANIC(NULL, "ahci: failed to reserve memory for abar");
	}

	abar_mem = (volatile HBA_MEM *)(AHCI_MMIO_VIRT_BASE + abar_page_off);
	ahci_dma_virt_cur_port = AHCI_MMIO_VIRT_BASE + ((abar_pages + 1ULL) * PAGE_SIZE);

	if ((abar_mem->cap2 & 0x1u) != 0) {
		abar_mem->bohc |= 0x2u;
		if ((abar_mem->bohc & 0x1u) != 0) {
			ahci_reg_mask_ctx_t bos_ctx = { .reg = &abar_mem->bohc, .mask = 0x1u };
			if (bwait(bits_cleared, &bos_ctx, BOUND_WAIT_STEP, BOUND_WAIT_UNIT_TOT)) {
				ahci_reg_mask_ctx_t bb_ctx = { .reg = &abar_mem->bohc, .mask = 0x8u };
				if (!bwait(bits_cleared, &bb_ctx, BOUND_WAIT_STEP, BOUND_WAIT_UNIT_TOT))
					debug_print_hex("[WARNING]: BB NOT CLEAR, BOHC currently set to: ", abar_mem->bohc);
			} else {
				debug_print_hex("[WARNING]: BOS NOT CLEAR, BOHC currently set to: ", abar_mem->bohc);
			}
		}
	}

	abar_mem->ghc |= (1u << 31);
	abar_mem->ghc |= HBA_GHC_HR;

	ahci_reg_mask_ctx_t hr_ctx = { .reg = &abar_mem->ghc, .mask = HBA_GHC_HR };
	if (!bwait(bits_cleared, &hr_ctx, BOUND_WAIT_STEP, BOUND_WAIT_DOUBLE_TOT))
		debug_print_hex("[WARNING]: HBA RESET (HR) DID NOT CLEAR, GHC currently set to: ", abar_mem->ghc);

	abar_mem->ghc |= (1u << 31);

	uint32_t cap = abar_mem->cap;
	max_ports = (cap & 0x1Fu) + 1u;
	num_cmd_slots = ((cap >> 8) & 0x1Fu) + 1u;

	if (ahci_irq_valid) {
		irq_assign_handler((int)ahci_irq_line, ahci_irq_handler);
		debug_print_hex("[AHCI]:Registered IRQ handler on line ", ahci_irq_line);
	} else {
		debug_print("[AHCI]:Warning - invalid PCI IRQ line, falling back to polling\n");
	}

	init_ports(abar_mem);

	//sector_hex_debug_print(0, 2048);
}

/* Public read wrapper around ahci_rw_sectors(). */
int ahci_read_sectors(int port_idx, uint64_t lba, uint32_t count, uint64_t buf_phys) {
	return ahci_rw_sectors(port_idx, lba, count, buf_phys, false);
}

/* Public write wrapper around ahci_rw_sectors(). */
int ahci_write_sectors(int port_idx, uint64_t lba, uint32_t count, uint64_t buf_phys) {
	return ahci_rw_sectors(port_idx, lba, count, buf_phys, true);
}
