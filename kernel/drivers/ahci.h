/*
 * ahci.h - Serial ATA / AHCI Host Bus Adapter definitions and public API
 * By AtlasTrooper
 *
 * Driver Structure & Architecture:
 *   - PCI/MMIO discovery lives in init_AHCI() (ahci.c), mapping ABAR (BAR5)
 *     into the kernel MMIO window and performing BIOS/OS handoff + HBA reset.
 *   - Each implemented port gets a port_state_t in ahci.c holding its
 *     Command List Base (CLB), Received FIS Base (FB), and per-slot Command
 *     Tables (CT) mapped via DMA helpers.
 *   - Command submission builds an H2D Register FIS and PRDT entries inside the
 *     selected slot's Command Table, links it via HBA_CMD_HEADER, updates
 *     software tracking masks, writes PxCI, and waits via bwait().
 *   - Interrupt handling (ahci_irq_handler) drains PxSERR/PxIS, latches
 *     errors/TFD, and retires completed slots in pending_mask/completed_mask.
 *   - Public block I/O entry points (ahci_read_sectors / ahci_write_sectors)
 *     delegate to ahci_rw_sectors() using LBA48 DMA extended commands.
 */

#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../stdlib/stdio.h"
#include "../io.h"
#include "../util.h"
#include "../mmu/heap.h"
#include "../idt/idt.h"
#include "timer.h"
#include "../serial.h"

/* Device signatures (PxSIG) */
#define SATA_SIG_ATA            0x00000101u  // SATA drive
#define SATA_SIG_ATAPI          0xEB140101u  // SATAPI drive
#define SATA_SIG_SEMB           0xC33C0101u  // Enclosure management bridge
#define SATA_SIG_PM             0x96690101u  // Port multiplier

/* Logical device classifications */
#define AHCI_DEV_NULL           0
#define AHCI_DEV_SATA           1
#define AHCI_DEV_SEMB           2
#define AHCI_DEV_PM             3
#define AHCI_DEV_SATAPI         4

/* SATA status (PxSSTS) link detection / power states */
#define HBA_PORT_IPM_ACTIVE     1u
#define HBA_PORT_DET_PRESENT    3u

/* Task File Data (PxTFD) status/error bits */
#define ATA_DEV_ERR             0x01u  // Task File Error bit
#define ATA_DEV_DRQ             0x08u  // Data Request ready
#define ATA_DEV_BUSY            0x80u  // Device busy

/* Port Command and Status (PxCMD) bits */
#define HBA_PxCMD_ST            (1u << 0)   // Start
#define HBA_PxCMD_FRE           (1u << 4)   // FIS Receive Enable
#define HBA_PxCMD_FR            (1u << 14)  // FIS Receive Running
#define HBA_PxCMD_CR            (1u << 15)  // Command List Running

/* Global HBA Control (GHC) bits */
#define HBA_GHC_HR              (1u << 0)   // HBA Reset
#define HBA_GHC_IE              (1u << 1)   // Global Interrupt Enable

/* Per-port Interrupt Status (PxIS) bits */
#define HBA_PxIS_DHRS           (1u << 0)   // Device-to-Host Register FIS Interrupt Status
#define HBA_PxIS_PSS            (1u << 1)   // PIO Setup FIS Interrupt Status
#define HBA_PxIS_DSS            (1u << 2)   // DMA Setup FIS Interrupt Status
#define HBA_PxIS_DPS            (1u << 5)   // Descriptor Processed Interrupt Status
#define HBA_PxIS_IFS            (1u << 27)  // Interface Fatal Error Status
#define HBA_PxIS_HBDS           (1u << 28)  // Host Bus Data Error Status
#define HBA_PxIS_HBFS           (1u << 29)  // Host Bus Fatal Error Status
#define HBA_PxIS_TFES           (1u << 30)  // Task File Error Status

/* Per-port Interrupt Enable (PxIE) bits */
#define HBA_PxIE_DHRE           (1u << 0)   // Device to Host Register FIS Interrupt Enable
#define HBA_PxIE_PSE            (1u << 1)   // PIO Setup FIS Interrupt Enable
#define HBA_PxIE_DSE            (1u << 2)   // DMA Setup FIS Interrupt Enable
#define HBA_PxIE_SDBE           (1u << 3)   // Set Device Bits FIS Interrupt Enable
#define HBA_PxIE_UFE            (1u << 4)   // Unknown FIS Interrupt Enable
#define HBA_PxIE_DPE            (1u << 5)   // Descriptor Processed Interrupt Enable
#define HBA_PxIE_PCE            (1u << 6)   // Port Change Interrupt Enable
#define HBA_PxIE_DMPE           (1u << 7)   // Device Mechanical Presence Enable
#define HBA_PxIE_PRCE           (1u << 22)  // PhyRdy Change Interrupt Enable
#define HBA_PxIE_IPME           (1u << 23)  // Incorrect Port Multiplier Status Enable
#define HBA_PxIE_OFE            (1u << 24)  // Overflow Interrupt Enable
#define HBA_PxIE_INFE           (1u << 26)  // Interface Non-fatal Error Enable
#define HBA_PxIE_IFE            (1u << 27)  // Interface Fatal Error Enable
#define HBA_PxIE_HBDE           (1u << 28)  // Host Bus Data Error Enable
#define HBA_PxIE_HBFE           (1u << 29)  // Host Bus Fatal Error Enable
#define HBA_PxIE_CPDE           (1u << 31)  // Cold Presence Detect Enable

// Alias matching the HFE shorthand (AHCI 1.3.1 names it Host Bus Fatal Error)
#define HBA_PxIE_HFE            HBA_PxIE_HBFE

/* ATA command opcodes */
#define ATA_CMD_READ_DMA_EX     0x25u  // Read DMA Extended (LBA48)
#define ATA_CMD_WRITE_DMA_EX    0x35u  // Write DMA Extended (LBA48)
#define ATA_CMD_FLUSH_CACHE_EX  0xEAu  // Flush Cache Extended (LBA48)
#define ATA_CMD_IDENTIFY        0xECu  // Identify Device (PIO/DMA data-in)

typedef enum {
	FIS_TYPE_REG_H2D    = 0x27,  // Register FIS - host to device
	FIS_TYPE_REG_D2H    = 0x34,  // Register FIS - device to host
	FIS_TYPE_DMA_ACT    = 0x39,  // DMA activate FIS - device to host
	FIS_TYPE_DMA_SETUP  = 0x41,  // DMA setup FIS - bidirectional
	FIS_TYPE_DATA       = 0x46,  // Data FIS - bidirectional
	FIS_TYPE_BIST       = 0x58,  // BIST activate FIS - bidirectional
	FIS_TYPE_PIO_SETUP  = 0x5F,  // PIO setup FIS - device to host
	FIS_TYPE_DEV_BITS   = 0xA1,  // Set device bits FIS - device to host
} FIS_TYPE;

#pragma region FIS_DS

typedef struct tagFIS_REG_H2D {
	// DWORD 0
	uint8_t  fis_type;    // FIS_TYPE_REG_H2D

	uint8_t  pmport:4;    // Port multiplier
	uint8_t  rsv0:3;      // Reserved
	uint8_t  c:1;         // 1: Command, 0: Control

	uint8_t  command;     // Command register
	uint8_t  featurel;    // Feature register, 7:0

	// DWORD 1
	uint8_t  lba0;        // LBA low register, 7:0
	uint8_t  lba1;        // LBA mid register, 15:8
	uint8_t  lba2;        // LBA high register, 23:16
	uint8_t  device;      // Device register

	// DWORD 2
	uint8_t  lba3;        // LBA register, 31:24
	uint8_t  lba4;        // LBA register, 39:32
	uint8_t  lba5;        // LBA register, 47:40
	uint8_t  featureh;    // Feature register, 15:8

	// DWORD 3
	uint8_t  countl;      // Count register, 7:0
	uint8_t  counth;      // Count register, 15:8
	uint8_t  icc;         // Isochronous command completion
	uint8_t  control;     // Control register

	// DWORD 4
	uint8_t  rsv1[4];     // Reserved
} FIS_REG_H2D;

typedef struct tagFIS_REG_D2H {
	// DWORD 0
	uint8_t  fis_type;    // FIS_TYPE_REG_D2H

	uint8_t  pmport:4;    // Port multiplier
	uint8_t  rsv0:2;      // Reserved
	uint8_t  i:1;         // Interrupt bit
	uint8_t  rsv1:1;      // Reserved

	uint8_t  status;      // Status register
	uint8_t  error;       // Error register

	// DWORD 1
	uint8_t  lba0;        // LBA low register, 7:0
	uint8_t  lba1;        // LBA mid register, 15:8
	uint8_t  lba2;        // LBA high register, 23:16
	uint8_t  device;      // Device register

	// DWORD 2
	uint8_t  lba3;        // LBA register, 31:24
	uint8_t  lba4;        // LBA register, 39:32
	uint8_t  lba5;        // LBA register, 47:40
	uint8_t  rsv2;        // Reserved

	// DWORD 3
	uint8_t  countl;      // Count register, 7:0
	uint8_t  counth;      // Count register, 15:8
	uint8_t  rsv3[2];     // Reserved

	// DWORD 4
	uint8_t  rsv4[4];     // Reserved
} FIS_REG_D2H;

typedef struct tagFIS_DATA {
	// DWORD 0
	uint8_t  fis_type;    // FIS_TYPE_DATA

	uint8_t  pmport:4;    // Port multiplier
	uint8_t  rsv0:4;      // Reserved

	uint8_t  rsv1[2];     // Reserved

	// DWORD 1 ~ N
	uint32_t data[1];     // Payload
} FIS_DATA;

typedef struct tagFIS_PIO_SETUP {
	// DWORD 0
	uint8_t  fis_type;    // FIS_TYPE_PIO_SETUP

	uint8_t  pmport:4;    // Port multiplier
	uint8_t  rsv0:1;      // Reserved
	uint8_t  d:1;         // Data transfer direction, 1 - device to host
	uint8_t  i:1;         // Interrupt bit
	uint8_t  rsv1:1;      // Reserved

	uint8_t  status;      // Status register
	uint8_t  error;       // Error register

	// DWORD 1
	uint8_t  lba0;        // LBA low register, 7:0
	uint8_t  lba1;        // LBA mid register, 15:8
	uint8_t  lba2;        // LBA high register, 23:16
	uint8_t  device;      // Device register

	// DWORD 2
	uint8_t  lba3;        // LBA register, 31:24
	uint8_t  lba4;        // LBA register, 39:32
	uint8_t  lba5;        // LBA register, 47:40
	uint8_t  rsv2;        // Reserved

	// DWORD 3
	uint8_t  countl;      // Count register, 7:0
	uint8_t  counth;      // Count register, 15:8
	uint8_t  rsv3;        // Reserved
	uint8_t  e_status;    // New value of status register

	// DWORD 4
	uint16_t tc;          // Transfer count
	uint8_t  rsv4[2];     // Reserved
} FIS_PIO_SETUP;

typedef struct tagFIS_DMA_SETUP {
	// DWORD 0
	uint8_t  fis_type;      // FIS_TYPE_DMA_SETUP

	uint8_t  pmport:4;      // Port multiplier
	uint8_t  rsv0:1;        // Reserved
	uint8_t  d:1;           // Data transfer direction, 1 - device to host
	uint8_t  i:1;           // Interrupt bit
	uint8_t  a:1;           // Auto-activate. Specifies if DMA Activate FIS is needed

	uint8_t  rsved[2];      // Reserved

	// DWORD 1&2
	uint64_t DMAbufferID;   // DMA Buffer Identifier. Used to identify DMA buffer in host memory.

	// DWORD 3
	uint32_t rsvd;          // More reserved

	// DWORD 4
	uint32_t DMAbufOffset;  // Byte offset into buffer. First 2 bits must be 0

	// DWORD 5
	uint32_t TransferCount; // Number of bytes to transfer. Bit 0 must be 0

	// DWORD 6
	uint32_t resvd;         // Reserved
} FIS_DMA_SETUP;

typedef struct tagFIS_DEV_BITS {
	// DWORD 0
	uint8_t  fis_type;    // FIS_TYPE_DEV_BITS

	uint8_t  pmport:4;    // Port multiplier
	uint8_t  rsv0:2;      // Reserved
	uint8_t  i:1;         // Interrupt bit
	uint8_t  n:1;         // Notification bit

	uint8_t  status_lo:3; // Status bits 2:0
	uint8_t  rsv1:1;      // Reserved
	uint8_t  status_hi:3; // Status bits 6:4
	uint8_t  rsv2:1;      // Reserved

	uint8_t  error;       // Error register

	// DWORD 1
	uint32_t rsv3;        // Reserved
} FIS_DEV_BITS;

#pragma endregion

#pragma region AHCI_CtrlRegs

typedef volatile struct PACKED tagHBA_PORT {
	uint32_t clb;         // 0x00, command list base address, 1K-byte aligned
	uint32_t clbu;        // 0x04, command list base address upper 32 bits
	uint32_t fb;          // 0x08, FIS base address, 256-byte aligned
	uint32_t fbu;         // 0x0C, FIS base address upper 32 bits
	uint32_t is;          // 0x10, interrupt status
	uint32_t ie;          // 0x14, interrupt enable
	uint32_t cmd;         // 0x18, command and status
	uint32_t rsv0;        // 0x1C, Reserved
	uint32_t tfd;         // 0x20, task file data
	uint32_t sig;         // 0x24, signature
	uint32_t ssts;        // 0x28, SATA status (SCR0:SStatus)
	uint32_t sctl;        // 0x2C, SATA control (SCR2:SControl)
	uint32_t serr;        // 0x30, SATA error (SCR1:SError)
	uint32_t sact;        // 0x34, SATA active (SCR3:SActive)
	uint32_t ci;          // 0x38, command issue
	uint32_t sntf;        // 0x3C, SATA notification (SCR4:SNotification)
	uint32_t fbs;         // 0x40, FIS-based switch control
	uint32_t rsv1[11];    // 0x44 ~ 0x6F, Reserved
	uint32_t vendor[4];   // 0x70 ~ 0x7F, vendor specific
} HBA_PORT;

typedef volatile struct PACKED tagHBA_MEM {
	// 0x00 - 0x2B, Generic Host Control
	uint32_t cap;         // 0x00, Host capability
	uint32_t ghc;         // 0x04, Global host control
	uint32_t is;          // 0x08, Interrupt status
	uint32_t pi;          // 0x0C, Port implemented
	uint32_t vs;          // 0x10, Version
	uint32_t ccc_ctl;     // 0x14, Command completion coalescing control
	uint32_t ccc_pts;     // 0x18, Command completion coalescing ports
	uint32_t em_loc;      // 0x1C, Enclosure management location
	uint32_t em_ctl;      // 0x20, Enclosure management control
	uint32_t cap2;        // 0x24, Host capabilities extended
	uint32_t bohc;        // 0x28, BIOS/OS handoff control and status

	// 0x2C - 0x9F, Reserved
	uint8_t  rsv[0xA0 - 0x2C];

	// 0xA0 - 0xFF, Vendor specific registers
	uint8_t  vendor[0x100 - 0xA0];

	// 0x100 - 0x10FF, Port control registers
	HBA_PORT ports[1];    // 1 ~ 32
} HBA_MEM;

#pragma endregion

#pragma region RECV_FIS

typedef volatile struct PACKED tagHBA_FIS {
	// 0x00
	FIS_DMA_SETUP dsfis;        // DMA Setup FIS
	uint8_t       pad0[4];

	// 0x20
	FIS_PIO_SETUP psfis;        // PIO Setup FIS
	uint8_t       pad1[12];

	// 0x40
	FIS_REG_D2H   rfis;         // Register - Device to Host FIS
	uint8_t       pad2[4];

	// 0x58
	FIS_DEV_BITS  sdbfis;       // Set Device Bit FIS

	// 0x60
	uint8_t       ufis[64];

	// 0xA0
	uint8_t       rsv[0x100 - 0xA0];
} HBA_FIS;

#pragma endregion

#pragma region CMD_HDR

typedef struct PACKED tagHBA_CMD_HEADER {
	// DW0
	uint8_t  cfl:5;             // Command FIS length in DWORDS, 2 ~ 16
	uint8_t  a:1;               // ATAPI
	uint8_t  w:1;               // Write, 1: H2D, 0: D2H
	uint8_t  p:1;               // Prefetchable

	uint8_t  r:1;               // Reset
	uint8_t  b:1;               // BIST
	uint8_t  c:1;               // Clear busy upon R_OK
	uint8_t  rsv0:1;            // Reserved
	uint8_t  pmp:4;             // Port multiplier port

	uint16_t prdtl;             // Physical region descriptor table length in entries

	// DW1
	volatile
	uint32_t prdbc;             // Physical region descriptor byte count transferred

	// DW2, 3
	uint32_t ctba;              // Command table descriptor base address
	uint32_t ctbau;             // Command table descriptor base address upper 32 bits

	// DW4 - 7
	uint32_t rsv1[4];           // Reserved
} HBA_CMD_HEADER;

#pragma endregion

#pragma region CMD_TBL_AND_PRDT

typedef struct PACKED tagHBA_PRDT_ENTRY {
	uint32_t dba;               // Data base address
	uint32_t dbau;              // Data base address upper 32 bits
	uint32_t rsv0;              // Reserved

	// DW3
	uint32_t dbc:22;            // Byte count, 4M max
	uint32_t rsv1:9;            // Reserved
	uint32_t i:1;               // Interrupt on completion
} HBA_PRDT_ENTRY;

typedef struct PACKED tagHBA_CMD_TBL {
	// 0x00
	uint8_t        cfis[64];         // Command FIS

	// 0x40
	uint8_t        acmd[16];         // ATAPI command, 12 or 16 bytes

	// 0x50
	uint8_t        rsv[48];          // Reserved

	// 0x80
	HBA_PRDT_ENTRY prdt_entry[1];    // Physical region descriptor table entries, 0 ~ 65535
} HBA_CMD_TBL;

#pragma endregion

/* Initializes PCI discovery, ABAR mapping, HBA reset, IRQ setup, and ports. */
void init_AHCI(void);

/* Services per-port AHCI interrupts, records errors/TFD, and retires slots. */
void ahci_irq_handler(system_state *sys);

/* Reads `count` 512-byte LBA48 sectors from `port_idx` into physical `buf_phys`. */
int ahci_read_sectors(int port_idx, uint64_t lba, uint32_t count, uint64_t buf_phys);

/* Writes `count` 512-byte LBA48 sectors to `port_idx` from physical `buf_phys`. */
int ahci_write_sectors(int port_idx, uint64_t lba, uint32_t count, uint64_t buf_phys);
