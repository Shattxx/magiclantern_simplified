MODEL = RP
FW_VERSION = 170

TOP_DIR = ../..

AUTOEXEC_BASE = 0x800000
FIR_BASE = 0x800120

#CANON_FIR  = CCF19102.FIR
# RP.170: model ID K433 (RP.160 had 0x412, copied from M50)
FIRMWARE_ID     = 0x00000433
#UPDATE_NAME_FIR = EOSRP170.FIR
MAIN_FIRMWARE_ADDR = 0xE0040000

# user_mem_start from cstart struct. Align to 0x10 up
RESTARTSTART = 0xa9570 # RP.170: user_mem_start = DryOS base 0xa8d68 + 0x800 = 0xa9568, +8 for 0x10 alignment

# Cortex A9, binaries loaded as Thumb
CFLAGS_PLATFORM = -mthumb -mlong-calls
PLATFORM_ARCH = armv7-a

ML_BOOT_OBJ = boot-d678.o
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/function_overrides.o $(BUILD_DIR)/test_features.o $(BUILD_DIR)/romremap_rp.o $(BUILD_DIR)/reclimit_rp.o $(BUILD_DIR)/silent_rp.o $(BUILD_DIR)/rawprobe_rp.o $(BUILD_DIR)/allirp_rp.o $(BUILD_DIR)/rawrec_rp.o $(BUILD_DIR)/crx_rp.o

include ../Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/cam_complete
