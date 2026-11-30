#include "ahci.h"

#pragma region PCI_DEFS

#define NUM_PORTS 32

#define PCI_ADDR 0xCF8
#define PCI_DATA 0xCFC

#define PCI_REG_ID 0x00
#define PCI_REG_CMD 0x04 
#define PCI_REG_TYPE 0x08

//Global PCI locations
#define PCI_REG_HEADER          0x0C    /* [23:16] header type (bit7 = multifn) */
#define PCI_REG_BAR5            0x24    // ABAR
#define PCI_REG_CAP_PTR         0x34    /* [7:0] capabilities list pointer      */
#define PCI_REG_INT             0x3C    /* [7:0] interrupt line [15:8] pin      */

//PCI_CMD_REG_structure
#define PCI_CMD_IO_SPACE        (1u << 0)
#define PCI_CMD_MEM_SPACE       (1u << 1)
#define PCI_CMD_BUS_MASTER      (1u << 2)
#define PCI_CMD_INT_DISABLE     (1u << 10)
 
// Class codes
#define PCI_CLASS_MASS_STORAGE  0x01
#define PCI_SUBCLASS_SATA       0x06
#define PCI_PROGIF_AHCI         0x01

//no device
#define NO_DEVICE_VENDOR_PORT 0xFFFF
#define NO_DEVICE_RET 0xFFFFFFFF

#define AHCI_MMIO_VIRT_BASE 0xFFFFA00000000000ULL

#pragma endregion


// #pragma region OSdev_helper_funcs
// //Checks if port is present and active, and if so returns it's type
// void probe_port(HBA_MEM *abar){
// 	// Search disk in implemented ports
// 	uint32_t pi = abar->pi;
// 	int i = 0;
// 	while (i<32)
// 	{
// 		if (pi & 1)
// 		{
// 			int dt = check_type(&abar->ports[i]);
// 			if (dt == AHCI_DEV_SATA)
// 			{
// 				trace_ahci("SATA drive found at port %d\n", i);
// 			}
// 			else if (dt == AHCI_DEV_SATAPI)
// 			{
// 				trace_ahci("SATAPI drive found at port %d\n", i);
// 			}
// 			else if (dt == AHCI_DEV_SEMB)
// 			{
// 				trace_ahci("SEMB drive found at port %d\n", i);
// 			}
// 			else if (dt == AHCI_DEV_PM)
// 			{
// 				trace_ahci("PM drive found at port %d\n", i);
// 			}
// 			else
// 			{
// 				trace_ahci("No drive found at port %d\n", i);
// 			}
// 		}

// 		pi >>= 1;
// 		i ++;
// 	}
// }

// // Check device type
// static int check_type(HBA_PORT *port){
// 	uint32_t ssts = port->ssts;

// 	uint8_t ipm = (ssts >> 8) & 0x0F;
// 	uint8_t det = ssts & 0x0F;

// 	if (det != HBA_PORT_DET_PRESENT)	// Check drive status
// 		return AHCI_DEV_NULL;
// 	if (ipm != HBA_PORT_IPM_ACTIVE)
// 		return AHCI_DEV_NULL;

// 	switch (port->sig)
// 	{
// 	case SATA_SIG_ATAPI:
// 		return AHCI_DEV_SATAPI;
// 	case SATA_SIG_SEMB:
// 		return AHCI_DEV_SEMB;
// 	case SATA_SIG_PM:
// 		return AHCI_DEV_PM;
// 	default:
// 		return AHCI_DEV_SATA;
// 	}
// }

// // Start command engine
// void start_cmd(HBA_PORT *port){
// 	// Wait until CR (bit15) is cleared
// 	while (port->cmd & HBA_PxCMD_CR)
// 		;

// 	// Set FRE (bit4) and ST (bit0)
// 	port->cmd |= HBA_PxCMD_FRE;
// 	port->cmd |= HBA_PxCMD_ST; 
// }

// // Stop command engine
// void stop_cmd(HBA_PORT *port){
// 	// Clear ST (bit0)
// 	port->cmd &= ~HBA_PxCMD_ST;

// 	// Clear FRE (bit4)
// 	port->cmd &= ~HBA_PxCMD_FRE;

// 	// Wait until FR (bit14), CR (bit15) are cleared
// 	while(1)
// 	{
// 		if (port->cmd & HBA_PxCMD_FR)
// 			continue;
// 		if (port->cmd & HBA_PxCMD_CR)
// 			continue;
// 		break;
// 	}

// }

// bool read(HBA_PORT *port, uint32_t startl, uint32_t starth, uint32_t count, uint16_t *buf){
// 	port->is = (uint32_t) -1;		// Clear pending interrupt bits
// 	int spin = 0; // Spin lock timeout counter
// 	int slot = find_cmdslot(port);
// 	if (slot == -1)
// 		return false;

// 	HBA_CMD_HEADER *cmdheader = (HBA_CMD_HEADER*)port->clb;
// 	cmdheader += slot;
// 	cmdheader->cfl = sizeof(FIS_REG_H2D)/sizeof(uint32_t);	// Command FIS size
// 	cmdheader->w = 0;		// Read from device
// 	cmdheader->prdtl = (uint16_t)((count-1)>>4) + 1;	// PRDT entries count

// 	HBA_CMD_TBL *cmdtbl = (HBA_CMD_TBL*)(cmdheader->ctba);
// 	memset(cmdtbl, 0, sizeof(HBA_CMD_TBL) +
//  		(cmdheader->prdtl-1)*sizeof(HBA_PRDT_ENTRY));

// 	// 8K bytes (16 sectors) per PRDT
// 	for (int i=0; i<cmdheader->prdtl-1; i++)
// 	{
// 		cmdtbl->prdt_entry[i].dba = (uint32_t) buf;
// 		cmdtbl->prdt_entry[i].dbc = 8*1024-1;	// 8K bytes (this value should always be set to 1 less than the actual value)
// 		cmdtbl->prdt_entry[i].i = 1;
// 		buf += 4*1024;	// 4K words
// 		count -= 16;	// 16 sectors
// 	}
// 	// Last entry
// 	cmdtbl->prdt_entry[i].dba = (uint32_t) buf;
// 	cmdtbl->prdt_entry[i].dbc = (count<<9)-1;	// 512 bytes per sector
// 	cmdtbl->prdt_entry[i].i = 1;

// 	// Setup command
// 	FIS_REG_H2D *cmdfis = (FIS_REG_H2D*)(&cmdtbl->cfis);

// 	cmdfis->fis_type = FIS_TYPE_REG_H2D;
// 	cmdfis->c = 1;	// Command
// 	cmdfis->command = ATA_CMD_READ_DMA_EX;

// 	cmdfis->lba0 = (uint8_t)startl;
// 	cmdfis->lba1 = (uint8_t)(startl>>8);
// 	cmdfis->lba2 = (uint8_t)(startl>>16);
// 	cmdfis->device = 1<<6;	// LBA mode

// 	cmdfis->lba3 = (uint8_t)(startl>>24);
// 	cmdfis->lba4 = (uint8_t)starth;
// 	cmdfis->lba5 = (uint8_t)(starth>>8);

// 	cmdfis->countl = count & 0xFF;
// 	cmdfis->counth = (count >> 8) & 0xFF;

// 	// The below loop waits until the port is no longer busy before issuing a new command
// 	while ((port->tfd & (ATA_DEV_BUSY | ATA_DEV_DRQ)) && spin < 1000000)
// 	{
// 		spin++;
// 	}
// 	if (spin == 1000000)
// 	{
// 		trace_ahci("Port is hung\n");
// 		return FALSE;
// 	}

// 	port->ci = 1<<slot;	// Issue command

// 	// Wait for completion
// 	while (1)
// 	{
// 		// In some longer duration reads, it may be helpful to spin on the DPS bit 
// 		// in the PxIS port field as well (1 << 5)
// 		if ((port->ci & (1<<slot)) == 0) 
// 			break;
// 		if (port->is & HBA_PxIS_TFES)	// Task file error
// 		{
// 			trace_ahci("Read disk error\n");
// 			return FALSE;
// 		}
// 	}

// 	// Check again
// 	if (port->is & HBA_PxIS_TFES)
// 	{
// 		trace_ahci("Read disk error\n");
// 		return FALSE;
// 	}

// 	return true;
// }

// // Find a free command list slot
// int find_cmdslot(HBA_PORT *port){
// 	// If not set in SACT and CI, the slot is free
// 	uint32_t slots = (port->sact | port->ci);
// 	for (int i=0; i< slots; i++)
// 	{
// 		if ((slots&1) == 0)
// 			return i;
// 		slots >>= 1;
// 	}
// 	trace_ahci("Cannot find free command list entry\n");
// 	return -1;
// }

// #pragma endregion 

static uint32_t pci_read_32(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset) {
	uint32_t addr = (1 <<31) |
	   (uint32_t)(bus << 16) |
	(uint32_t)(device << 11) |
	   (uint32_t)(func << 8) |
	   (offset & 0xFC);
	outl(PCI_ADDR, addr);
	return inl(PCI_DATA);
}

static void pci_write_32(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset, uint32_t val) {
	uint32_t addr = (1 <<31) |
	   (uint32_t)(bus << 16) |
    (uint32_t)(device << 11) | 
	   (uint32_t)(func << 8) |
	   (offset & 0xFC);

	outl(PCI_ADDR, addr);
	outl(PCI_DATA, val);
}

void init_AHCI() {
	//Init step 1: int, dma, memspace access in  pci reg
	//step 2, find BARV
	uint32_t barf = 0;
	for(int i = 0; i < 256; i++) {
		uint32_t dev_confirm;
		uint32_t class;
		for(int j = 0; j < 32; j++) {
			for(int k = 0x00; k < 0x08; k++) {
				dev_confirm = pci_read_32(i,j,k,0x00);
				if (k == 0 && ((dev_confirm == NO_DEVICE_RET) ||
					(dev_confirm == NO_DEVICE_VENDOR_PORT))) {break;}
				class = pci_read_32(i,j,k, 0x08);
				if(((class>>24) & 0xFF) == PCI_CLASS_MASS_STORAGE
				&& ((class>>16) & 0xFF) == PCI_SUBCLASS_SATA
				&& ((class>>8) & 0xFF) == PCI_PROGIF_AHCI)
				{
					barf = pci_read_32(i,j,k, PCI_REG_BAR5);
					uint32_t pci_ctrl_output = (pci_read_32(i,j,k, 0x04) | 0x0006)& ~0x0400;
					pci_write_32(i,j,k,0x04, pci_ctrl_output);
					goto found;
				}
				
			}
		}
	}
	found:
	if(barf ==0) KPANIC(NULL, "ahci: no controller or invalid BARF"); //for now
	barf &= ~0xFu;

	//mmio and PCD
	uint64_t abar_phys_page = (uint64_t)barf & ~0xFFFULL;
	uint64_t abar_page_off  = (uint64_t)barf & 0xFFFULL;
	for(int i = 0; i <2;i++){
		int is_abar_resered = vmm_map_page(vmm_get_kernel_context(),
								AHCI_MMIO_VIRT_BASE+(i*PAGE_SIZE),
								abar_phys_page + (i*PAGE_SIZE),
								VMM_FLAGS_KERNEL_MMIO | vmm_nx_flag()
		);
		if(is_abar_resered != 0) KPANIC(NULL, "ahci: failed to reserve memory for abar");
	}

	volatile HBA_MEM *abar_mem = (HBA_MEM*)(AHCI_MMIO_VIRT_BASE + abar_page_off);
	
	abar_mem->ghc |= (1<<31);

	if(abar_mem->cap2 & 0x1 != 0){
		/*
		BIOS handoff sequence.

		key bits and whatnot:
		Bit 0 (0x00000001 — BOS): BIOS Owned Semaphore. Set by firmware when BIOS owns the HBA.
		Bit 1 (0x00000002 — OOS): OS Owned Semaphore. Set by the OS driver to request ownership.
		Bit 3 (0x00000008 — BB): BIOS Busy. Firmware sets this while completing a handoff transition.
		Bit 4 (0x00000010 — OOC): OS Ownership Change status bit (write-1-to-clear if used).
		*/

		abar_mem->bohc |= 0x2;
		if(abar_mem->bohc & 0x1 == 0x1) {
			
		}

	}
	
	//calc cap and pi
	uint32_t max_ports = (abar_mem->cap & 0x1F)+1;
	



}