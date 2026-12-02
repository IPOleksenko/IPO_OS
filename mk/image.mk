# OS image and disk targets

.PHONY: image disks clean-disks

image: $(OS_BIN)

# Assemble unified OS image: boot sector (LBA 0) + 33-sector GPT gap (LBA 1..33) + kernel (LBA 34+)
$(OS_BIN): $(BOOT_BIN) $(KERNEL_BIN)
	@mkdir -p $(dir $@)
	@{ cat $(BOOT_BIN); dd if=/dev/zero bs=512 count=33 status=none; cat $(KERNEL_BIN); } > $@
	@sz=$$(stat -c %s $@); \
	max=$$((4078 * 512)); \
	echo "[image] Built unified OS image: $@ ($$sz / $$max bytes, $$(( (sz + 511) / 512 )) / 4078 sectors)"; \
	if [ $$sz -gt $$max ]; then \
		echo "[image] ERROR: $@ exceeds 4078 sectors (would corrupt STORAGE_POOL_PRIMARY_SB_LBA)!"; \
		exit 1; \
	fi

# Create an 8 GiB (8192 MiB) raw disk image if missing and write boot/kernel image
$(DISK_IMG): $(OS_BIN)
	@mkdir -p $(DISK_DIR)
	@if [ ! -f "$@" ]; then \
		truncate -s 8192M $@; \
		echo "[disk] Created 8 GiB virtual disk: $@"; \
	fi
	@dd if=$(OS_BIN) of=$@ bs=512 conv=notrunc status=none
	@echo "[disk] Installed $(OS_BIN) -> $@"

disks: $(DISK_IMG)

clean-disks:
	rm -rf $(DISK_DIR)
