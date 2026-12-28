CC := gcc
LD := ld
QEMU := qemu-system-x86_64
XORRISO := xorriso
CURL := curl
BUILD := build
# test builds the kernel again in its own dir with SELFTEST
KDIR ?= $(BUILD)

# deps, fetched into build/
LIMINE_VERSION := 12.9.6
LIMINE_URL := https://github.com/limine-bootloader/limine/releases/download/v$(LIMINE_VERSION)/limine-$(LIMINE_VERSION).tar.gz
PLEX_URL := https://raw.githubusercontent.com/IBM/plex/v6.4.0/IBM-Plex-Mono/fonts/complete/ttf/IBMPlexMono-Regular.ttf

LIMINE_DIR := $(BUILD)/limine-$(LIMINE_VERSION)
LIMINE_BIN := $(LIMINE_DIR)/bin
PLEX_TTF := $(BUILD)/IBMPlexMono-Regular.ttf
FONT := $(BUILD)/plexmono.font
DEPS_STAMPS := $(LIMINE_DIR)/configure $(FONT)

# for run-uefi
OVMF := /usr/share/ovmf/x64/OVMF.4m.fd

# no red zone: irqs clobber it
# no loop patterns: mem.c would call itself
CFLAGS := -m64 -std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-pie -fno-pic -fno-stack-protector -fno-builtin -fno-asynchronous-unwind-tables -fno-lto -mno-red-zone -mgeneral-regs-only -mcmodel=kernel -fno-tree-loop-distribute-patterns
CFLAGS += -Iabi -Ikernel/include -Ikernel/klibc -I$(LIMINE_DIR)/limine-protocol/include -MMD -MP
ifdef SELFTEST
CFLAGS += -DSELFTEST
endif

LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 -T kernel/linker.ld

# all kernel .c files
KERNEL_SRCS := $(sort $(shell find kernel -name '*.c'))
KERNEL_OBJS := $(patsubst kernel/%.c,$(KDIR)/kernel/%.o,$(KERNEL_SRCS))

INITRAMFS := $(BUILD)/initramfs.tar

# jinx builds the toolchain mlibc user and ports and their bin lands in the initramfs
PORTS := base-files user fastfetch bash
JINX := $(CURDIR)/jinx
JINX_BUILD := $(BUILD)/jinx
SYSROOT := $(BUILD)/sysroot

ISO := $(KDIR)/narc.iso
ISO_ROOT := $(KDIR)/iso_root

.PHONY: all deps run run-uefi test clean distclean check
.SECONDARY:
.NOTINTERMEDIATE: $(SYSROOT)
all: $(ISO)

deps: $(DEPS_STAMPS) $(LIMINE_BIN)/limine

$(LIMINE_DIR)/configure:
	@mkdir -p $(BUILD)
	$(CURL) -fL -o $(BUILD)/limine-$(LIMINE_VERSION).tar.gz $(LIMINE_URL)
	tar xzf $(BUILD)/limine-$(LIMINE_VERSION).tar.gz -C $(BUILD)
	rm $(BUILD)/limine-$(LIMINE_VERSION).tar.gz
	@touch $@

$(PLEX_TTF):
	@mkdir -p $(BUILD)
	$(CURL) -fL -o $@ $(PLEX_URL)

$(FONT): tools/mkfont.py $(PLEX_TTF)
	python3 tools/mkfont.py $(PLEX_TTF) $@

# x86_64 only, needs nasm and mtools
$(LIMINE_BIN)/limine: | $(LIMINE_DIR)/configure
	cd $(LIMINE_DIR) && ./configure -q --enable-bios --enable-bios-cd --enable-uefi-x86-64 --enable-uefi-ia32 --enable-uefi-cd
	$(MAKE) -C $(LIMINE_DIR)

# headers come from deps
$(KDIR)/kernel/%.o: kernel/%.c | $(DEPS_STAMPS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(KDIR)/kernel/console/terminal.o: $(FONT)

$(INITRAMFS): $(SYSROOT)
	tar --format=ustar --transform='s,^usr/bin/,bin/,' -cf $@ -C $(SYSROOT) $$(cd $(SYSROOT) && echo usr/bin/* etc)

# jinx builds binutils gcc and mlibc on the first run so it takes a while
# dirs are listed too so a deleted file also counts as a change
$(SYSROOT): $(shell find Jinxfile build-support host-recipes recipes user base abi)
	@[ -f $(JINX_BUILD)/.jinx-parameters ] || $(JINX) init $(CURDIR)/$(JINX_BUILD)
	cd $(JINX_BUILD) && $(JINX) build $(PORTS)
	rm -rf $@ $@.tmp
	cd $(JINX_BUILD) && $(JINX) install $(CURDIR)/$@.tmp $(PORTS)
	mv $@.tmp $@

$(KDIR)/kernel.elf: $(KERNEL_OBJS) kernel/linker.ld
	$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJS)

# bios + uefi iso
$(ISO): $(KDIR)/kernel.elf $(INITRAMFS) boot/limine.conf $(LIMINE_BIN)/limine
	rm -rf $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/boot/limine $(ISO_ROOT)/EFI/BOOT
	cp $(KDIR)/kernel.elf $(ISO_ROOT)/boot/kernel.elf
	cp $(INITRAMFS) $(ISO_ROOT)/boot/initramfs.tar
	cp boot/limine.conf $(ISO_ROOT)/boot/limine/
	cp $(LIMINE_BIN)/limine-bios.sys $(LIMINE_BIN)/limine-bios-cd.bin $(LIMINE_BIN)/limine-uefi-cd.bin $(ISO_ROOT)/boot/limine/
	cp $(LIMINE_BIN)/BOOTX64.EFI $(LIMINE_BIN)/BOOTIA32.EFI $(ISO_ROOT)/EFI/BOOT/
	$(XORRISO) -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
		-apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		$(ISO_ROOT) -o $@ 2>/dev/null
	$(LIMINE_BIN)/limine bios-install $@

# readelf is localized
check: all
	@echo 'ELF entry:'
	@LC_ALL=C readelf -h $(KDIR)/kernel.elf | grep 'Entry point'
	@echo 'ISO size:'
	@wc -c $(ISO)

run: all
	$(QEMU) -M q35 -smp 4 -m 256M -cdrom $(ISO) -boot d -serial stdio

run-uefi: all
	$(QEMU) -M q35 -smp 4 -m 256M -drive if=pflash,unit=0,format=raw,file=$(OVMF),readonly=on -cdrom $(ISO) -boot d -serial stdio

# isa-debug-exit makes qemu exit with 1 when every test passed
test: $(INITRAMFS)
	$(MAKE) KDIR=$(BUILD)/test SELFTEST=1 $(BUILD)/test/narc.iso
	timeout 120 $(QEMU) -M q35 -smp 4 -m 256M -cdrom $(BUILD)/test/narc.iso -boot d -serial stdio -display none -no-reboot \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04; [ $$? -eq 1 ]

# keeps deps
clean:
	rm -rf $(KDIR)/kernel $(KDIR)/kernel.elf $(INITRAMFS) $(ISO_ROOT) $(ISO) $(BUILD)/test

distclean:
	rm -rf $(BUILD)

-include $(KERNEL_OBJS:.o=.d)
