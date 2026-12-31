# VestigiumVersio — convolution reverb for the Noise Engineering Versio
#
# Runs from QSPI flash through the Daisy bootloader, like ChambersVersio:
#   make program-boot   once per module: installs the bootloader
#   make program-dfu    flashes the firmware together with its IRs
#   make program-code   flashes only the code

TARGET = VestigiumVersio

# First target in the file, so plain `make` still builds everything
default: all

CPP_SOURCES = VestigiumVersio.cpp ir_blob.cpp itcm_init.cpp

# Keep copy loops as loops: newlib-nano's memcpy and memset work byte by byte
OPT = -O3 -fno-tree-loop-distribute-patterns
C_INCLUDES += -I.

# make LOG=1 BUILD_DIR=build_log: reports load and render times over USB
ifdef LOG
C_DEFS += -DVV_LOG
endif

APP_TYPE = BOOT_QSPI
LDSCRIPT = vestigium_qspi.lds

LIBDAISY_DIR = libDaisy
DAISYSP_DIR  = DaisySP

SYSTEM_FILES_DIR = $(LIBDAISY_DIR)/core
include $(SYSTEM_FILES_DIR)/Makefile

# Only the code, when the IRs are unchanged and already on the module: 128 KB
# instead of almost 8 MB. The image has the code in front, see vestigium_qspi.lds.
program-code: all
	head -c 131072 $(BUILD_DIR)/$(TARGET).bin > $(BUILD_DIR)/code.bin
	dfu-util -w -a 0 -s 0x90040000:leave -D $(BUILD_DIR)/code.bin -d ,0483:df11

# Rebuild the IR bank when the converter or anything in IRs/ changes. A stamp of
# the file list is compared because names contain spaces, which make can't handle.
PYTHON ?= python

$(BUILD_DIR)/ir_blob.o: ir_bank.bin
$(BUILD_DIR)/$(TARGET).elf: vestigium_qspi.lds

ir_bank.bin: tools/build_ir_bank.py ir_list.stamp
	$(PYTHON) tools/build_ir_bank.py IRs $@

ir_list.stamp: FORCE
	@find IRs -type f -printf '%p %s %T@\n' | sort > $@.new; \
	if cmp -s $@.new $@; then rm $@.new; else mv $@.new $@; fi

FORCE:
.PHONY: default program-code FORCE
