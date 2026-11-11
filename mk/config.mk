# ==================================================
#                     TOOLS
# ==================================================

ASM     := nasm
CC      := gcc
LD      := ld
AR      := ar
OBJCOPY := objcopy
QEMU    := qemu-system-i386


# ==================================================
#                 PROJECT DIRECTORIES
# ==================================================

SRC          := src
BUILD        := build


# ==================================================
#                 OUTPUT / ARTIFACTS
# ==================================================

BOOT_BIN   := $(BUILD)/boot/boot.bin

KERNEL_ELF := $(BUILD)/kernel/kernel.elf
KERNEL_BIN := $(BUILD)/kernel/kernel.bin
OS_IMAGE   := $(BUILD)/IPO_OS.img

DISKS_DIR  := $(BUILD)/disks
DISK_IMG   := $(DISKS_DIR)/disk.img
DISK_ISO   := $(DISKS_DIR)/disk.iso


# ==================================================
#                 LIBRARY PATHS
# ==================================================

LIB_BUILD_DIR := $(BUILD)/lib
LIB_A         := $(LIB_BUILD_DIR)/libk.a


# ==================================================
#                 BOOT CONFIG PATHS
# ==================================================

BOOT_CFG_IN    := $(SRC)/boot/config.inc.in
STAGE1_CFG_IN  := $(SRC)/boot/stage1/config.inc.in
STAGE2_CFG_IN  := $(SRC)/boot/stage2/config.inc.in

BOOT_CFG_OUT   := $(BUILD)/boot/config.inc
STAGE1_CFG_OUT := $(BUILD)/boot/stage1/config.inc
STAGE2_CFG_OUT := $(BUILD)/boot/stage2/config.inc


# ==================================================
#            KERNEL & SUBSYSTEM SOURCES
# ==================================================

KERNEL_DIRS   := $(SRC)/kernel $(SRC)/drivers $(SRC)/fs $(SRC)/net $(SRC)/graphics

SRCS_C        := $(filter-out $(SRC)/kernel/kernel32.c, $(shell find $(KERNEL_DIRS) -type f -name '*.c' 2>/dev/null))
SRCS_ASM      := $(filter-out $(SRC)/kernel/entry32.asm, $(shell find $(KERNEL_DIRS) -type f -name '*.asm' 2>/dev/null))
SRCS_S        := $(shell find $(KERNEL_DIRS) -type f -name '*.s' 2>/dev/null)
SRCS_CAPS_S   := $(shell find $(KERNEL_DIRS) -type f -name '*.S' 2>/dev/null)


# ==================================================
#                 LIBRARY / KERNEL OBJECTS
# ==================================================

LIB_OBJS := \
	$(patsubst $(SRC)/%.c,   $(BUILD)/kernel/%.o, $(SRCS_C)) \
	$(patsubst $(SRC)/%.asm, $(BUILD)/kernel/%.o, $(SRCS_ASM)) \
	$(patsubst $(SRC)/%.s,   $(BUILD)/kernel/%.o, $(SRCS_S)) \
	$(patsubst $(SRC)/%.S,   $(BUILD)/kernel/%.o, $(SRCS_CAPS_S))

KERNEL_OBJS := $(LIB_OBJS)


# ==================================================
#                 RUNTIME / LINKER LIBS
# ==================================================

LIBGCC := $(shell $(CC) -m32 -print-libgcc-file-name)


# ==================================================
#                     FLAGS
# ==================================================

ASM_BIN_FLAGS := -f bin \
	-I$(SRC)/boot \
	-I$(SRC)/boot/stage1 \
	-I$(SRC)/boot/stage2 \
	-I$(BUILD)/boot \
	-I$(BUILD)/boot/stage1 \
	-I$(BUILD)/boot/stage2

ASM_ELF_FLAGS := -f elf32

LIB_CFLAGS := -m32 \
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

AUDIODEV ?= pa

QEMU_SERIAL_FLAGS := -serial stdio

# ==================================================
#            BIOS & BOOT FIRMWARE
# ==================================================

# Optional complete BIOS image (not the <32 KiB payload; e.g. IPO_BIOS/build/bios.bin)
BIOS ?=

# Optional custom Boot Firmware (e.g. make run BOOT_FIRMWARE=../IPO_Boot_Firmware/build/boot_firmware.bin)
BOOT_FIRMWARE  ?=

# If both are specified, BOOT_FIRMWARE takes precedence. Either selected file is attached as the system BIOS ROM.
ifneq ($(BOOT_FIRMWARE),)
  QEMU_BIOS_FLAGS := -bios $(BOOT_FIRMWARE)
else ifneq ($(BIOS),)
  QEMU_BIOS_FLAGS := -bios $(BIOS)
endif

CPU ?= pentium3,+rdrand

QEMU_FLAGS := 	-M pc -cpu $(CPU) -m 2048 \
				$(QEMU_BIOS_FLAGS) \
				-drive format=raw,file=$(OS_IMAGE),if=ide,index=0,file.locking=off \
              	-drive format=raw,file=$(DISK_IMG),if=ide,index=1,file.locking=off \
               	-cdrom $(DISK_ISO) \
               	-device sb16,audiodev=snd \
               	-audiodev $(AUDIODEV),id=snd -machine pcspk-audiodev=snd \
               	$(QEMU_NET_FLAGS) \
				$(QEMU_SERIAL_FLAGS)
