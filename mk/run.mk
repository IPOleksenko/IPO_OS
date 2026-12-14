setup-tap:
	@./tools/setup-tap.sh $(TAP_DEV)

run:
ifneq ($(BOOT_FIRMWARE),)
	@if [ ! -f "$(BOOT_FIRMWARE)" ]; then \
		echo "ERROR: Boot Firmware binary '$(BOOT_FIRMWARE)' not found!" >&2; \
		exit 1; \
	fi
	@echo "================================================================="
	@echo "[IPO_OS] Launching QEMU with Boot Firmware: $(BOOT_FIRMWARE)"
ifneq ($(BIOS),)
	@echo "[IPO_OS] BIOS is ignored because BOOT_FIRMWARE is set."
endif
	@echo "================================================================="
else ifneq ($(BIOS),)
	@if [ ! -f "$(BIOS)" ]; then \
		echo "ERROR: BIOS binary '$(BIOS)' not found!" >&2; \
		exit 1; \
	fi
	@echo "================================================================="
	@echo "[IPO_OS] Launching QEMU with BIOS: $(BIOS)"
	@echo "================================================================="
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
	$(QEMU) $(QEMU_FLAGS)

.PHONY: setup-tap run
