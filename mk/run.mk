setup-tap:
	@./tools/setup-tap.sh $(TAP_DEV)

run:
ifneq ($(BOOT_FIRMWARE),)
	@if [ ! -f "$(BOOT_FIRMWARE)" ]; then \
		echo "ERROR: Boot Firmware binary '$(BOOT_FIRMWARE)' not found!" >&2; \
		exit 1; \
	fi
endif
ifneq ($(BIOS),)
	@if [ ! -f "$(BIOS)" ]; then \
		echo "ERROR: BIOS binary '$(BIOS)' not found!" >&2; \
		exit 1; \
	fi
endif
ifeq ($(NET_MODE),tap)
	@$(MAKE) setup-tap || { \
		echo "[network] TAP setup failed; restarting with QEMU user networking."; \
		$(MAKE) run NET_MODE=user; \
		exit $$?; \
	}
endif
	@if [ "$(AUDIODEV)" = "auto" ] && [ "$(QEMU_AUDIODEV)" != "pa" ]; then \
		echo "[audio] PulseAudio unavailable; falling back to AUDIODEV=$(QEMU_AUDIODEV)."; \
	fi
ifneq ($(BOOT_FIRMWARE),)
ifneq ($(BIOS),)
	@bios_file="$(BIOS)"; tmp_bios=""; \
	trap 'if [ -n "$$tmp_bios" ]; then rm -f "$$tmp_bios"; fi' EXIT; \
	bios_size=$$(stat -c %s "$$bios_file"); \
	if [ "$$bios_size" -eq 262144 ]; then \
		tmp_bios=$$(mktemp /tmp/ipo-bios-bank.XXXXXX.bin); \
		dd if="$$bios_file" of="$$tmp_bios" bs=1 skip=196608 count=57344 status=none; \
		bios_file="$$tmp_bios"; \
	elif [ "$$bios_size" -gt 57344 ]; then \
		echo "ERROR: BIOS file '$$bios_file' ($$bios_size B) must be <= 57344 B or a 262144 B ROM image." >&2; \
		exit 1; \
	fi; \
	$(QEMU) $(QEMU_FLAGS) -device loader,file="$$bios_file",addr=0xFFFF0000,force-raw=on
else
	$(QEMU) $(QEMU_FLAGS)
endif
else
	$(QEMU) $(QEMU_FLAGS)
endif

.PHONY: setup-tap run
