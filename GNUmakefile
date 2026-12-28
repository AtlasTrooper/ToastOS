.SUFFIXES:

# ========================
# Toolchain
# ========================
CC   = x86_64-elf-gcc
LD   = x86_64-elf-ld
NASM = nasm
QEMU = qemu-system-x86_64

# ========================
# Flags
# ========================
CFLAGS = -std=gnu11 -g -ffreestanding -O2 -Wall -Wextra \
	-fno-stack-protector -fno-stack-check -fno-lto -fno-PIC \
	-ffunction-sections -fdata-sections \
	-m64 -march=x86-64 -mabi=sysv \
	-mno-80387 -mno-mmx -mno-sse -mno-sse2 \
	-mno-red-zone -mcmodel=kernel

CPPFLAGS = -Ikernel -MMD -MP

NASMFLAGS = -f elf64 -g -F dwarf -Wall

LDFLAGS = -m elf_x86_64 -nostdlib -static \
	-z max-page-size=0x1000 --gc-sections \
	-T linker.ld

QEMU_BASE_FLAGS = -serial stdio -m 1G -device ahci,id=ahci
QEMU_SSD_FLAGS  = -drive id=ssd0,file=$(SSD_IMG),if=none,format=raw \
                  -device ide-hd,drive=ssd0,bus=ahci.0,rotation_rate=1,model="ToastSSD"

OVMF       = /usr/share/edk2/x64/OVMF.4m.fd

BOCHS      = bochs
BOCHSRC    = bochsrc.txt

# ========================
# Directories / outputs
# ========================
BUILD      = build
ISO_DIR    = isodir
KERNEL_ELF = $(BUILD)/kernel.elf
ISO        = $(BUILD)/toast.iso
SSD_IMG    = $(BUILD)/ssd.img
SSD_SIZE_M ?= 64
LOG_FILE   ?= $(BUILD)/qemu.log

# ========================
# Source discovery
# ========================
C_SRCS    := $(shell find kernel -type f -name '*.c' | LC_ALL=C sort)
# dlmalloc.c is #included directly by heap.c as a single translation unit
# so the dlmalloc_config.h defines are in scope before any dlmalloc code.
# Compiling it standalone would miss those defines and crash my shit.
C_SRCS    := $(filter-out kernel/mmu/dlmalloc.c, $(C_SRCS))
ASM_SRCS  := $(shell find kernel -type f \( -name '*.s' -o -name '*.S' \) | LC_ALL=C sort)
NASM_SRCS := $(shell find kernel -type f -name '*.asm' | LC_ALL=C sort)
PSF_SRCS  := $(shell find kernel -type f -name '*.psf' | LC_ALL=C sort)

OBJS := $(patsubst kernel/%.c,   $(BUILD)/%.c.o,   $(C_SRCS))   \
        $(patsubst kernel/%.s,   $(BUILD)/%.s.o,   $(filter %.s,  $(ASM_SRCS))) \
        $(patsubst kernel/%.S,   $(BUILD)/%.S.o,   $(filter %.S,  $(ASM_SRCS))) \
        $(patsubst kernel/%.asm, $(BUILD)/%.asm.o, $(NASM_SRCS)) \
        $(patsubst kernel/%.psf, $(BUILD)/%.psf.o, $(PSF_SRCS))

DEPS := $(OBJS:.o=.d)

# ========================
# Default target
# ========================
.PHONY: all
all: run

# ========================
# Compile C
# ========================
$(BUILD)/%.c.o: kernel/%.c GNUmakefile
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

# ========================
# Assemble GAS (.S)
# ========================
$(BUILD)/%.s.o: kernel/%.s GNUmakefile
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

$(BUILD)/%.S.o: kernel/%.S GNUmakefile
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

# ========================
# Assemble NASM (.asm)
# ========================
$(BUILD)/%.asm.o: kernel/%.asm GNUmakefile
	mkdir -p $(dir $@)
	$(NASM) $(NASMFLAGS) $< -o $@

# ========================
# PC Screen fonts (.psf)
# ========================
$(BUILD)/%.psf.o: kernel/%.psf GNUmakefile
	mkdir -p $(dir $@)
	objcopy -O elf64-x86-64 -B i386 -I binary $< $@

# ========================
# Link kernel
# ========================
$(KERNEL_ELF): GNUmakefile linker.ld $(OBJS)
	mkdir -p $(BUILD)
	$(LD) $(LDFLAGS) $(OBJS) -o $@

# ========================
# Build ISO (Limine CD-ROM)
# ========================
$(ISO): $(KERNEL_ELF)
	mkdir -p $(ISO_DIR)/EFI/BOOT
	cp $(KERNEL_ELF)             $(ISO_DIR)/kernel.elf
	cp limine.cfg                $(ISO_DIR)/
	cp limine/limine-bios.sys    $(ISO_DIR)/
	cp limine/limine-bios-cd.bin $(ISO_DIR)/
	cp limine/limine-uefi-cd.bin $(ISO_DIR)/
	cp limine/BOOTX64.EFI        $(ISO_DIR)/EFI/BOOT/
	cp limine/BOOTIA32.EFI       $(ISO_DIR)/EFI/BOOT/
	xorriso -as mkisofs \
		-b limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table \
		--efi-boot limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image \
		--protective-msdos-label \
		$(ISO_DIR) -o $(ISO)
	limine bios-install $(ISO)

.PHONY: iso
iso: $(ISO)

# ========================
# AHCI Storage Device Image
# ========================
$(SSD_IMG):
	@mkdir -p $(BUILD)
	@echo "==> Creating $(SSD_SIZE_M)MB raw AHCI SSD image..."
	dd if=/dev/zero of=$@ bs=1M count=$(SSD_SIZE_M) status=none

.PHONY: ssd
ssd: $(SSD_IMG)

# ========================
# Run in QEMU (ISO + AHCI SSD)
# ========================
.PHONY: run
run: $(ISO) $(SSD_IMG)
	$(QEMU) -cdrom $(ISO) $(QEMU_BASE_FLAGS) $(QEMU_SSD_FLAGS)

.PHONY: qemu-debug
qemu-debug: $(ISO) $(SSD_IMG)
	$(QEMU) -cdrom $(ISO) $(QEMU_BASE_FLAGS) $(QEMU_SSD_FLAGS) -d int -no-reboot -no-shutdown

.PHONY: run-log
run-log: $(ISO) $(SSD_IMG)
	@mkdir -p $(dir $(LOG_FILE))
	$(QEMU) -cdrom $(ISO) $(QEMU_BASE_FLAGS) $(QEMU_SSD_FLAGS) 2>&1 | tee $(LOG_FILE)

# ========================
# Bochs debugger
# ========================
.PHONY: bochs-debug
bochs-debug: $(ISO)
	$(BOCHS) -q -f $(BOCHSRC) -debugger

.PHONY: bochs
bochs: $(ISO)
	$(BOCHS) -q -f $(BOCHSRC)

# ========================
# Clean
# ========================
.PHONY: clean
clean:
	rm -rf $(BUILD) $(ISO_DIR)

-include $(DEPS)