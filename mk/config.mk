# Tools

ASM     := nasm
CC      := gcc
LD      := ld
AR      := ar
OBJCOPY := objcopy
QEMU    := qemu-system-x86_64

# Project directories

SRC          := src
BUILD        := build

# Output artifacts

BOOT_BIN     := $(BUILD)/boot/boot.bin
KERNEL_ELF   := $(BUILD)/kernel/kernel.elf
KERNEL_BIN   := $(BUILD)/kernel/kernel.bin
OS_BIN       := $(BUILD)/IPO_OS.bin
OS_IMAGE     := $(OS_BIN)

DISK_DIR     := $(BUILD)/disks
DISK_IMG     := $(DISK_DIR)/disk.img

# Library paths

LIB_BUILD_DIR := $(BUILD)/lib
LIB_A         := $(LIB_BUILD_DIR)/libk.a

# Boot configuration

BOOT_CFG_IN    := $(SRC)/boot/config.inc.in
BOOT_CFG_OUT   := $(BUILD)/boot/config.inc

# Kernel and subsystem sources

KERNEL_DIRS     := $(SRC)/kernel $(SRC)/drivers $(SRC)/fs

SRCS_C          := $(filter-out $(SRC)/kernel/kernel.c, $(shell find $(KERNEL_DIRS) -type f -name '*.c' 2>/dev/null))
SRCS_ASM_COMMON := $(filter-out \
	$(SRC)/kernel/entry.asm \
	$(SRC)/kernel/arch/x86/syscall.asm \
	$(SRC)/kernel/arch/x86/smp_trampoline.asm, \
	$(shell find $(KERNEL_DIRS) -type f -name '*.asm' 2>/dev/null))
SRCS_S          := $(shell find $(KERNEL_DIRS) -type f -name '*.s' 2>/dev/null)
SRCS_CAPS_S     := $(shell find $(KERNEL_DIRS) -type f -name '*.S' 2>/dev/null)

# Unified kernel objects

LIB_OBJS := \
	$(patsubst $(SRC)/%.c,   $(BUILD)/kernel/%.o, $(SRCS_C)) \
	$(patsubst $(SRC)/%.asm, $(BUILD)/kernel/%.o, $(SRCS_ASM_COMMON)) \
	$(BUILD)/kernel/kernel/arch/x86/syscall.o \
	$(BUILD)/kernel/kernel/arch/x86/smp_trampoline.o \
	$(patsubst $(SRC)/%.s,   $(BUILD)/kernel/%.o, $(SRCS_S)) \
	$(patsubst $(SRC)/%.S,   $(BUILD)/kernel/%.o, $(SRCS_CAPS_S))

KERNEL_OBJS := $(LIB_OBJS)

# Runtime / linker libraries

LIBGCC   := $(shell $(CC) -m32 -print-libgcc-file-name)

# Compiler / assembler flags

ASM_BIN_FLAGS := -f bin \
	-I$(SRC)/boot \
	-I$(BUILD)/boot

ASM_ELF_FLAGS := -f elf32

LIB_CFLAGS := -m32 -march=i386 -mtune=generic -mno-sse -mno-mmx -Os -fno-strict-aliasing -fno-omit-frame-pointer \
	-ffreestanding \
	-fno-pic -fno-pie \
	-fno-builtin \
	-nostdlib -nostartfiles \
	-fno-asynchronous-unwind-tables \
	-fno-unwind-tables \
	-I$(SRC)/include

LD_FLAGS := -T $(SRC)/kernel/linker.ld -nostdlib

NET_MODE ?= tap
TAP_DEV  ?= tap0

ifeq ($(NET_MODE),tap)
  QEMU_NET_FLAGS := -netdev tap,id=net0,ifname=$(TAP_DEV),script=no,downscript=no -device rtl8139,netdev=net0
else
  QEMU_NET_FLAGS := -netdev user,id=net0,net=192.168.7.0/24,host=192.168.7.1,dns=192.168.7.3,dhcpstart=192.168.7.2,hostfwd=tcp::8080-:8080,hostfwd=tcp::8000-:8000 -device rtl8139,netdev=net0
endif

AUDIODEV ?= auto

ifeq ($(AUDIODEV),auto)
  QEMU_AUDIODEV := $(shell \
    if command -v pactl >/dev/null 2>&1 && timeout 1 pactl info >/dev/null 2>&1; then \
      echo pa; \
    elif command -v pw-cli >/dev/null 2>&1 && timeout 1 pw-cli ls Node >/dev/null 2>&1; then \
      echo pipewire; \
    elif [ -r /proc/asound/cards ] && grep -qE '^[[:space:]]*[0-9]+' /proc/asound/cards 2>/dev/null; then \
      echo alsa; \
    else \
      echo none; \
    fi)
else
  QEMU_AUDIODEV := $(AUDIODEV)
endif

QEMU_SERIAL_FLAGS := -serial stdio

# BIOS and Boot Firmware options

BIOS ?=
BOOT_FIRMWARE  ?=

ifneq ($(BOOT_FIRMWARE),)
  QEMU_BIOS_FLAGS := -bios $(BOOT_FIRMWARE)
else ifneq ($(BIOS),)
  QEMU_BIOS_FLAGS := -bios $(BIOS)
endif

CPU ?= qemu64,+rdrand
SMP ?= 4
# Auto-size guest RAM from host MemAvailable so QEMU never OOMs on tighter hosts like WSL
MEM ?= $(shell awk '/^MemAvailable:/ { avail_mb = int($$2 / 1024); target = int((avail_mb * 60) / 100); target = int(target / 256) * 256; if (target > 8192) target = 8192; if (target < 512) target = 512; print target; exit }' /proc/meminfo 2>/dev/null || echo 2048)
GPU ?= auto

ifeq ($(GPU),auto)
  ifneq ($(DISPLAY),)
    QEMU_GPU_FLAGS := -device virtio-vga-gl -display sdl,gl=on
  else
    QEMU_GPU_FLAGS := -device virtio-vga
  endif
else ifeq ($(GPU),virgl)
  QEMU_GPU_FLAGS := -device virtio-vga-gl -display sdl,gl=on
else ifeq ($(GPU),vga-gl)
  QEMU_GPU_FLAGS := -device virtio-vga-gl -display sdl,gl=on
else ifeq ($(GPU),virgl-pci)
  QEMU_GPU_FLAGS := -vga none -device virtio-gpu-gl-pci -display sdl,gl=on
else ifeq ($(GPU),virtio2d)
  QEMU_GPU_FLAGS := -device virtio-vga
else
  QEMU_GPU_FLAGS := -vga std
endif

BT_HOST_VID ?=
BT_HOST_PID ?=

ifeq ($(and $(BT_HOST_VID),$(BT_HOST_PID)),)
  QEMU_BT_FLAGS :=
else
  QEMU_BT_FLAGS := -device usb-host,bus=xhci.0,port=1.5,vendorid=$(BT_HOST_VID),productid=$(BT_HOST_PID)
endif

QEMU_FLAGS := 	-M pc -cpu $(CPU) -smp $(SMP) -m $(MEM) \
				$(QEMU_BIOS_FLAGS) \
				$(QEMU_GPU_FLAGS) \
				-device virtio-tablet-pci \
				-device virtio-keyboard-pci \
				-device virtio-rng-pci \
				-device virtio-serial-pci \
				-device virtio-balloon-pci \
				-device qemu-xhci,id=xhci \
				-device usb-hub,bus=xhci.0,port=1 \
				-device usb-kbd,bus=xhci.0,port=1.1 \
				-device usb-audio,bus=xhci.0,port=1.4,audiodev=snd \
				$(QEMU_BT_FLAGS) \
				-chardev null,id=com2 -device isa-serial,index=1,chardev=com2 \
				-device sdhci-pci \
				-device i6300esb -watchdog-action none \
				-drive format=raw,file=$(DISK_IMG),if=ide,index=0,file.locking=off \
               	-device sb16,audiodev=snd \
               	-device intel-hda -device hda-micro,audiodev=snd \
               	-audiodev $(QEMU_AUDIODEV),id=snd -machine pcspk-audiodev=snd \
               	$(QEMU_NET_FLAGS) \
				$(QEMU_SERIAL_FLAGS)
