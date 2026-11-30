CC := gcc
LD := ld
QEMU := qemu-system-x86_64
XORRISO := xorriso
CURL := curl
GIT := git
BUILD := build

# deps, fetched into build/
LIMINE_VERSION := 12.9.6
LIMINE_URL := https://github.com/limine-bootloader/limine/releases/download/v$(LIMINE_VERSION)/limine-$(LIMINE_VERSION).tar.gz
FLANTERM_URL := https://github.com/mintsuki/flanterm.git
FLANTERM_REF := v3.1.2

LIMINE_DIR := $(BUILD)/limine-$(LIMINE_VERSION)
LIMINE_BIN := $(LIMINE_DIR)/bin
FLANTERM_DIR := $(BUILD)/flanterm
DEPS_STAMPS := $(LIMINE_DIR)/configure $(FLANTERM_DIR)/.git

# for run-uefi
OVMF := /usr/share/ovmf/x64/OVMF.4m.fd

# no red zone: irqs clobber it
# no loop patterns: mem.c would call itself
CFLAGS := -m64 -std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-pie -fno-pic -fno-stack-protector -fno-builtin -fno-asynchronous-unwind-tables -fno-lto -mno-red-zone -mgeneral-regs-only -mcmodel=kernel -fno-tree-loop-distribute-patterns
CFLAGS += -Ikernel/include -Ikernel/klibc -I$(LIMINE_DIR)/limine-protocol/include -I$(FLANTERM_DIR)/src -MMD -MP

LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 -T kernel/linker.ld

# all kernel .c files
KERNEL_SRCS := $(sort $(shell find kernel -name '*.c'))
KERNEL_OBJS := $(patsubst kernel/%.c,$(BUILD)/kernel/%.o,$(KERNEL_SRCS))

FLANTERM_SRCS := $(FLANTERM_DIR)/src/flanterm.c $(FLANTERM_DIR)/src/flanterm_backends/fb.c
FLANTERM_OBJS := $(patsubst $(FLANTERM_DIR)/src/%.c,$(BUILD)/flanterm-obj/%.o,$(FLANTERM_SRCS))

# user code, no sse (limine leaves it off)
USER_CFLAGS := -m64 -std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-pie -fno-pic -fno-stack-protector -fno-builtin -fno-asynchronous-unwind-tables -mgeneral-regs-only -fno-tree-loop-distribute-patterns
USER_PROGS := sh ls cat echo hello crash cli a b spin parent div ud mem tls sys
USER_ELFS := $(patsubst %,$(BUILD)/user/%.elf,$(USER_PROGS))
INITRAMFS := $(BUILD)/initramfs.tar

# ports are built by jinx in ports and their bin lands in the initramfs
PORTS := hello
JINX := $(CURDIR)/ports/jinx
JINX_BUILD := $(BUILD)/jinx
SYSROOT := $(BUILD)/sysroot

ISO := $(BUILD)/narc.iso
ISO_ROOT := $(BUILD)/iso_root

.PHONY: all deps run run-uefi clean distclean check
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

$(FLANTERM_DIR)/.git:
	$(GIT) clone --branch=$(FLANTERM_REF) --depth=1 $(FLANTERM_URL) $(FLANTERM_DIR)

# x86_64 only, needs nasm and mtools
$(LIMINE_BIN)/limine: | $(LIMINE_DIR)/configure
	cd $(LIMINE_DIR) && ./configure -q --enable-bios --enable-bios-cd --enable-uefi-x86-64 --enable-uefi-ia32 --enable-uefi-cd
	$(MAKE) -C $(LIMINE_DIR)

# headers come from deps
$(BUILD)/kernel/%.o: kernel/%.c | $(DEPS_STAMPS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/kernel/console/wallpaper.o: assets/narcito_bg.rgb

$(BUILD)/user/%.o: user/%.c user/libc.h
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD)/user/%.elf: $(BUILD)/user/%.o $(BUILD)/user/libc.o user/linker.ld
	$(LD) -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 -T user/linker.ld -o $@ $(BUILD)/user/libc.o $<

$(INITRAMFS): $(USER_ELFS) user/welcome.txt $(SYSROOT)
	tar --format=ustar --transform='s,^\(.*\)\.elf$$,bin/\1,' --transform='s,^usr/bin/,bin/,' -cf $@ -C $(BUILD)/user $(notdir $(USER_ELFS)) -C $(CURDIR)/user welcome.txt \
		-C $(CURDIR)/$(SYSROOT) $$(cd $(SYSROOT) && echo usr/bin/*)

# jinx builds binutils gcc mlibc and the ports on the first run so it takes a while
$(SYSROOT): $(shell find ports/Jinxfile ports/build-support ports/host-recipes ports/recipes ports/hello -type f)
	@[ -f $(JINX_BUILD)/.jinx-parameters ] || (cd ports && $(JINX) init $(CURDIR)/$(JINX_BUILD))
	cd $(JINX_BUILD) && $(JINX) build $(PORTS)
	rm -rf $@ $@.tmp
	cd $(JINX_BUILD) && $(JINX) install $(CURDIR)/$@.tmp $(PORTS)
	mv $@.tmp $@

$(FLANTERM_SRCS): | $(FLANTERM_DIR)/.git

$(BUILD)/flanterm-obj/%.o: $(FLANTERM_DIR)/src/%.c | $(DEPS_STAMPS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DFLANTERM_FB_DISABLE_BUMP_ALLOC -w -c $< -o $@

$(BUILD)/kernel.elf: $(KERNEL_OBJS) $(FLANTERM_OBJS) kernel/linker.ld
	$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJS) $(FLANTERM_OBJS)

# bios + uefi iso
$(ISO): $(BUILD)/kernel.elf $(INITRAMFS) boot/limine.conf $(LIMINE_BIN)/limine
	rm -rf $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/boot/limine $(ISO_ROOT)/EFI/BOOT
	cp $(BUILD)/kernel.elf $(ISO_ROOT)/boot/kernel.elf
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
	@LC_ALL=C readelf -h $(BUILD)/kernel.elf | grep 'Entry point'
	@echo 'ISO size:'
	@wc -c $(ISO)

run: all
	$(QEMU) -M q35 -m 256M -cdrom $(ISO) -boot d -serial stdio

run-uefi: all
	$(QEMU) -M q35 -m 256M -drive if=pflash,unit=0,format=raw,file=$(OVMF),readonly=on -cdrom $(ISO) -boot d -serial stdio

# keeps deps
clean:
	rm -rf $(BUILD)/kernel $(BUILD)/flanterm-obj $(BUILD)/user $(BUILD)/kernel.elf $(INITRAMFS) $(ISO_ROOT) $(ISO)

distclean:
	rm -rf $(BUILD)

-include $(KERNEL_OBJS:.o=.d) $(FLANTERM_OBJS:.o=.d)
