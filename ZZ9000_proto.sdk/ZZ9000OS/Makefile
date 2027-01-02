# ZZ9000OS Standalone Makefile
#
# Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Replaces Xilinx SDK auto-generated build system
#
# Requires: ARM GNU Toolchain with newlib (NOT picolibc)
#
# macOS:  brew install --cask gcc-arm-embedded
# Linux:  Download the official toolchain (15.3.rel2, as CI uses) from:
#         https://gitlab.arm.com/tooling/gnu-toolchains-for-arm/-/releases
#         (The Debian gcc-arm-none-eabi package uses picolibc, which is
#         incompatible with the Xilinx BSP that depends on newlib internals
#         like _impure_ptr and stdout.)
#
# Tested with: arm-none-eabi-gcc 12.2, 14.2, 15.2 (Arm GNU Toolchain).
# Release builds use Arm GNU Toolchain 15.3.rel2 (CI and the Docker wrappers).

CC = arm-none-eabi-gcc
OBJCOPY = arm-none-eabi-objcopy
AR = arm-none-eabi-ar
SIZE = arm-none-eabi-size
CC_FOR_BUILD ?= cc

CPU_FLAGS = -mcpu=cortex-a9 -marm -mfpu=neon -mfloat-abi=hard

# Paths
SRC_DIR = src
BSP_DIR = ../zz9000_bsp_new/ps7_cortexa9_0
BSP_INC = $(BSP_DIR)/include
BSP_LIB = $(BSP_DIR)/lib
BSP_MMU_SRC = $(BSP_DIR)/libsrc/standalone_v6_8/src/translation_table.S
BSP_MMU_OBJ = $(BUILD_DIR)/bsp/translation_table.o
BSP_IICPS_DIR = $(BSP_DIR)/libsrc/iicps_v3_8/src
BSP_IICPS_OBJ = $(BUILD_DIR)/bsp/xiicps_master.o
BSP_SDPS_DIR = $(BSP_DIR)/libsrc/sdps_v3_6/src
BSP_SDPS_SRC = $(BSP_SDPS_DIR)/xsdps.c
BSP_SDPS_OBJ = $(BUILD_DIR)/bsp/xsdps.o
BSP_SDPSOPT_SRC = $(BSP_SDPS_DIR)/xsdps_options.c
BSP_SDPSOPT_OBJ = $(BUILD_DIR)/bsp/xsdps_options.o
BSP_FF_DIR = $(BSP_DIR)/libsrc/xilffs_v4_0/src
BSP_DISKIO_SRC = $(BSP_FF_DIR)/diskio.c
BSP_DISKIO_OBJ = $(BUILD_DIR)/bsp/diskio.o
BUILD_DIR = build
LIBJPEG_TURBO_VERSION ?= 3.1.4.1
LIBJPEG_TURBO_DIR ?= $(BUILD_DIR)/deps/libjpeg-turbo/$(LIBJPEG_TURBO_VERSION)
LIBJPEG_TURBO_SRC ?= $(LIBJPEG_TURBO_DIR)/src
LIBJPEG_TURBO_BUILD ?= $(LIBJPEG_TURBO_DIR)/build-simd
LIBJPEG_TURBO_LIB ?= $(LIBJPEG_TURBO_BUILD)/libjpeg.a
ZLIB_VERSION ?= 1.3.2
ZLIB_DIR ?= $(BUILD_DIR)/deps/zlib/$(ZLIB_VERSION)
ZLIB_SRC ?= $(ZLIB_DIR)/src
ZLIB_BUILD ?= $(ZLIB_DIR)/build
ZLIB_LIB ?= $(ZLIB_BUILD)/libz.a
LIBPNG_VERSION ?= 1.6.58
LIBPNG_DIR ?= $(BUILD_DIR)/deps/libpng/$(LIBPNG_VERSION)
LIBPNG_SRC ?= $(LIBPNG_DIR)/src
LIBPNG_BUILD ?= $(LIBPNG_DIR)/build-neon
LIBPNG_LIB ?= $(LIBPNG_BUILD)/liblibpng16_static.a
LZMA_SDK_VERSION ?= 26.01
LZMA_SDK_DIR ?= $(BUILD_DIR)/deps/lzma-sdk/$(LZMA_SDK_VERSION)
LZMA_SDK_SRC ?= $(LZMA_SDK_DIR)/src
LZMA_SDK_BUILD ?= $(LZMA_SDK_DIR)/build
LIBWEBP_VERSION ?= 1.6.0
LIBWEBP_DIR ?= $(BUILD_DIR)/deps/libwebp/$(LIBWEBP_VERSION)
LIBWEBP_ARM_DIR ?= $(LIBWEBP_DIR)/arm
LIBWEBP_INCLUDE_DIR ?= $(LIBWEBP_ARM_DIR)/include
LIBWEBP_LIB_DIR ?= $(LIBWEBP_ARM_DIR)/lib
LIBWEBP_DECODER_LIB ?= $(LIBWEBP_LIB_DIR)/libwebpdecoder.a
LIBWEBP_DEMUX_LIB ?= $(LIBWEBP_LIB_DIR)/libwebpdemux.a
LIBMPEG2_VERSION ?= 0.5.1
LIBMPEG2_DIR ?= $(BUILD_DIR)/deps/libmpeg2/$(LIBMPEG2_VERSION)
LIBMPEG2_LIB ?= $(LIBMPEG2_DIR)/arm/libmpeg2.a
LIBMPEG2_INCLUDE_DIR ?= $(LIBMPEG2_DIR)/arm/include
A52_VERSION ?= 0.7.4
A52_DIR ?= $(BUILD_DIR)/deps/a52dec/$(A52_VERSION)
A52_LIB ?= $(A52_DIR)/arm/liba52.a
A52_INCLUDE_DIR ?= $(A52_DIR)/arm/include
LIBFLAC_VERSION ?= 1.5.0
LIBFLAC_DIR ?= $(BUILD_DIR)/deps/flac/$(LIBFLAC_VERSION)
LIBFLAC_LIB ?= $(LIBFLAC_DIR)/arm/libflacdec.a
LIBFLAC_INCLUDE_DIR ?= $(LIBFLAC_DIR)/arm/include
# Must match the pins in build_vorbis.sh (libogg version, Tremor commit).
LIBVORBIS_TAG ?= ogg-1.3.6-tremor-820fb3237ea8
LIBVORBIS_DIR ?= $(BUILD_DIR)/deps/vorbis/$(LIBVORBIS_TAG)
LIBVORBIS_LIB ?= $(LIBVORBIS_DIR)/arm/libvorbisdec.a
LIBVORBIS_INCLUDE_DIR ?= $(LIBVORBIS_DIR)/arm/include
LIBVPX_VERSION ?= 1.17.0
LIBVPX_DIR ?= $(BUILD_DIR)/deps/vpx/$(LIBVPX_VERSION)
LIBVPX_LIB ?= $(LIBVPX_DIR)/arm/libvpxdec.a
LIBVPX_INCLUDE_DIR ?= $(LIBVPX_DIR)/arm/include
LIBOPUS_VERSION ?= 1.6.1
LIBOPUS_DIR ?= $(BUILD_DIR)/deps/opus/$(LIBOPUS_VERSION)
LIBOPUS_LIB ?= $(LIBOPUS_DIR)/arm/libopusdec.a
LIBOPUS_INCLUDE_DIR ?= $(LIBOPUS_DIR)/arm/include

INCLUDES = -I$(SRC_DIR) -I$(SRC_DIR)/bearssl -I$(BSP_INC)
# The ARM app SDK headers come from AAR, fetched by sdk/scripts/fetch-aar.sh.
include ../../sdk/aar.mk
INCLUDES += -I$(AAR_DIR)/include
INCLUDES += -I$(LIBJPEG_TURBO_BUILD) -I$(LIBJPEG_TURBO_SRC)/src
INCLUDES += -I$(ZLIB_SRC)
INCLUDES += -I$(LIBPNG_BUILD) -I$(LIBPNG_SRC)
INCLUDES += -I$(LIBWEBP_INCLUDE_DIR)
INCLUDES += -I$(LIBFLAC_INCLUDE_DIR) -I$(LIBVORBIS_INCLUDE_DIR)
INCLUDES += -I$(LIBVPX_INCLUDE_DIR) -I$(LIBOPUS_INCLUDE_DIR)
INCLUDES += -I$(LZMA_SDK_SRC)/C

# Common flags (shared by all optimization levels). Warnings are errors;
# WERROR= turns that off, e.g. for a compiler other than the CI one.
WERROR ?= -Werror
COMMON_FLAGS = $(INCLUDES) -Wall $(WERROR) -c
COMMON_FLAGS += -ffunction-sections -fdata-sections
COMMON_FLAGS += -fno-unwind-tables -fno-asynchronous-unwind-tables
COMMON_FLAGS += -fno-strict-aliasing
COMMON_FLAGS += -DCONFIG_EHCI_IS_TDI
# TXFIFO threshold tuning: raises the EHCI TX FIFO fill threshold
# from 2 to 4 DWORDs before a transaction is launched. Compensates
# for DDR / AXI pipeline latency on platforms where the RTG engine
# contests the AXI bus — the EHCI controller would otherwise drain
# its FIFO faster than DDR can refill it, producing Data Buffer
# Errors (status=0x20) on HS bulk OUT.
COMMON_FLAGS += -DCONFIG_USB_EHCI_TXFIFO_THRESH=4

# RasterIX is physically absent from ordinary bitstreams.  Keep every CSR
# access out of their firmware by making the platform registration opt-in.
# RasterIX command payloads use PL330 after its start-up self-test; short
# packets retain the cheaper MMIO path.
MINIGL_RASTERIX ?= 0
MINIGL_RIX_DMA ?= 1
ifeq ($(MINIGL_RASTERIX),1)
EXTRA_CFLAGS += -DMINIGL_RASTERIX=1 -DMINIGL_RIX_DMA=$(MINIGL_RIX_DMA)
endif

# Set to 1 only for the SVC round-trip measurement firmware.
ZZAPP_SVC_PROBES ?= 0
ifneq ($(filter 0 1,$(ZZAPP_SVC_PROBES)),$(ZZAPP_SVC_PROBES))
$(error ZZAPP_SVC_PROBES must be 0 or 1)
endif

# Set to 1 to collect app SVC and GL performance counters.
ZZAPP_PERF_COUNTERS ?= 0
ifneq ($(filter 0 1,$(ZZAPP_PERF_COUNTERS)),$(ZZAPP_PERF_COUNTERS))
$(error ZZAPP_PERF_COUNTERS must be 0 or 1)
endif

# -O2 flags (default for all files)
EXTRA_CFLAGS ?=
override EXTRA_CFLAGS += -DZZAPP_PERF_COUNTERS=$(ZZAPP_PERF_COUNTERS) \
	-DZZAPP_SVC_PROBES=$(ZZAPP_SVC_PROBES)
ZZ9000_BUILD_GIT ?= unknown
ZZ9000_BUILD_DIRTY ?= unknown
ZZ9000_BUILD_DATE ?= unknown

# Instruction set and optimisation per object, measured on the card (kit
# flags-ab-1, 2026-11-08). Default: ARM at -O2, for everything on a pixel,
# sample, DMA or interrupt path. gfx.c was -O3 until that kit showed no RTG
# or GLQuake difference at -O2 (31 KB smaller). Keep files with
# ARM-state or naked inline assembly (core2.c, zzapp_host.c) ARM.
#
# Control-path objects (configuration, loaders, firmware update, app and
# module bookkeeping, diagnostics, boot): Thumb-2 at -Os.
SIZE_OBJS = adc.o bootrom.o build_id.o fw_update.o gamma.o host_reboot.o newlib_compat.o platform.o \
	random_source.o sd_activity_led.o sd_boot.o sd_boot_deadline.o sdk_aperture_layout.o \
	sdk_decode_reclaim.o sdk_media_session.o sdk_video_mpeg2_glue.o \
	sdk_video_webm_module.o usb.o usb/ulpi-viewport.o usb/usb_hub.o \
	usb_proxy_diag.o watchdog.o zz_config.o zzapp_api.o zzapp_loader.o \
	zzapp_services.o zzm_loader.o zzm_manifest.o zzm_registry.o
# Throughput objects (USB host and mass storage, SD, Ethernet, TLS crypto,
# LZH, the Amiga mailbox handler, surface/card allocators): Thumb-2 at -O2.
# No loss against ARM on the card; network downloads were faster.
THUMB_OBJS = usb/ehci-hcd.o usb/usb.o usb/usb_storage.o usb/ehci-zynq.o \
	bsp/xsdps.o bsp/xsdps_options.o bsp/diskio.o fat_extent.o sd_storage.o \
	block_store.o block_store_job.o ethernet.o \
	ethernet_mcast.o sdk_crypto.o sdk_mailbox.o card_pool.o \
	surface_allocator.o sdk_surface.o sdk_media_profile.o zzm_minigl_host.o \
	zzm_runtime.o
SIZE_CFLAGS :=
$(addprefix $(BUILD_DIR)/,$(SIZE_OBJS)): SIZE_CFLAGS := -mthumb -Os
$(addprefix $(BUILD_DIR)/,$(THUMB_OBJS)): SIZE_CFLAGS := -mthumb
$(BUILD_DIR)/bearssl/%.o $(BUILD_DIR)/lzh/%.o: SIZE_CFLAGS := -mthumb

CFLAGS = $(CPU_FLAGS) $(COMMON_FLAGS) -O2 $(SIZE_CFLAGS) $(EXTRA_CFLAGS)
CFLAGS += -DZZ9000_BUILD_GIT=\"$(ZZ9000_BUILD_GIT)\"
CFLAGS += -DZZ9000_BUILD_DIRTY=\"$(ZZ9000_BUILD_DIRTY)\"
CFLAGS += -DZZ9000_BUILD_DATE=\"$(ZZ9000_BUILD_DATE)\"

# Linker flags
LDFLAGS = $(CPU_FLAGS)
LDFLAGS += -Wl,-build-id=none
LDFLAGS += -Wl,--gc-sections
# The image is one bare-metal load segment; access permissions come from the
# MMU translation table at run time, not from the ELF program headers.
LDFLAGS += -Wl,--no-warn-rwx-segments
LDFLAGS += -specs=$(SRC_DIR)/Xilinx.spec
LDFLAGS += -Wl,-T -Wl,$(SRC_DIR)/lscript.ld
LDFLAGS += -Wl,-Map,$(BUILD_DIR)/ZZ9000OS.map
LDFLAGS += -L$(BSP_LIB)
# Route every BSP cache entry point through the locked PL310 wrapper
# (src/l2_maint.c), including calls made inside the BSP archive itself.
LDFLAGS += -Wl,--wrap=Xil_DCacheFlushRange -Wl,--wrap=Xil_DCacheInvalidateRange
LDFLAGS += -Wl,--wrap=Xil_DCacheFlush -Wl,--wrap=Xil_L2CacheFlush
LDFLAGS += -Wl,--wrap=Xil_ICacheInvalidateRange
# Section attribute changes also reach the core-1 template and app tables
# (src/zzapp_as.c).
LDFLAGS += -Wl,--wrap=Xil_SetTlbAttributes
# Keep firmware, modules and the BSP's sleep routines in one time domain.
LDFLAGS += -Wl,--wrap=XTime_GetTime

# Libraries (order matters for --start-group)
LIBS = $(LIBFLAC_LIB) $(LIBVORBIS_LIB) $(LIBPNG_LIB) $(ZLIB_LIB) $(LIBJPEG_TURBO_LIB) -lm -Wl,--start-group,-lxil,-lxilffs,-lgcc,-lc,--end-group

# Source files
C_SRCS = \
	$(SRC_DIR)/main.c \
	$(SRC_DIR)/cpu_clock.c \
	$(SRC_DIR)/gfx.c \
	$(SRC_DIR)/video.c \
	$(SRC_DIR)/gamma.c \
	$(SRC_DIR)/zz_video_modes.c \
	$(SRC_DIR)/ethernet.c \
	$(SRC_DIR)/ethernet_mcast.c \
	$(SRC_DIR)/hdmi.c \
	$(SRC_DIR)/interrupt.c \
	$(SRC_DIR)/platform.c \
	$(SRC_DIR)/adc.c \
	$(SRC_DIR)/ax.c \
	$(SRC_DIR)/audio_dsp_watch.c \
	$(SRC_DIR)/audio_fabric.c \
	$(SRC_DIR)/audio_fabric_lease.c \
	$(SRC_DIR)/audio_fabric_stream_codec.c \
	$(SRC_DIR)/sdk_decode_owners.c \
	$(SRC_DIR)/sdk_decode_heap.c \
	$(SRC_DIR)/audio_voice.c \
	$(SRC_DIR)/audio_voice_session.c \
	$(SRC_DIR)/audio_capture.c \
	$(SRC_DIR)/audio_convert.c \
	$(SRC_DIR)/audio_convert_tables.c \
	$(SRC_DIR)/audio_pump_preconvert.c \
	$(SRC_DIR)/audio_scene.c \
	$(SRC_DIR)/sdk_audio_control.c \
	$(SRC_DIR)/bootrom.c \
	$(SRC_DIR)/core2.c \
	$(SRC_DIR)/core1_console.c \
	$(SRC_DIR)/scheduler.c \
	$(SRC_DIR)/scheduler_arm.c \
	$(SRC_DIR)/zzm_minigl_host.c \
	$(SRC_DIR)/native_present.c \
	$(SRC_DIR)/scheduler_stress.c \
	$(SRC_DIR)/sdk_smp_lock.c \
	$(SRC_DIR)/sdk_smp_lock_arm.c \
	$(SRC_DIR)/l2_maint.c \
	$(SRC_DIR)/sdk_decode_reclaim.c \
	$(SRC_DIR)/sdk_decode_reclaim_arm.c \
	$(SRC_DIR)/dma_acc.c \
	$(SRC_DIR)/dma_rtg.c \
	$(SRC_DIR)/surface_allocator.c \
	$(SRC_DIR)/card_pool.c \
	$(SRC_DIR)/rasterix_fence_guard.c \
	$(SRC_DIR)/zzapp_mem.c \
	$(SRC_DIR)/zzapp_as.c \
	$(SRC_DIR)/zzapp_rec.c \
	$(SRC_DIR)/zzapp_xport.c \
	$(SRC_DIR)/zzapp_debug.c \
	$(SRC_DIR)/zzapp_kernel.c \
	$(SRC_DIR)/cpu_tls.c \
	$(SRC_DIR)/sdk_palette.c \
	$(SRC_DIR)/zzapp_svc.c \
	$(SRC_DIR)/zzapp_loader.c \
	$(SRC_DIR)/zzapp_host.c \
	$(SRC_DIR)/zzapp_api.c \
	$(SRC_DIR)/overlay.c \
	$(SRC_DIR)/usb.c \
	$(SRC_DIR)/mp3/decode_mp3.c \
	$(SRC_DIR)/usb/ehci-hcd.c \
	$(SRC_DIR)/usb/ehci-iso.c \
	$(SRC_DIR)/usb/ehci-zynq.c \
	$(SRC_DIR)/usb/ulpi-viewport.c \
	$(SRC_DIR)/usb/ulpi.c \
	$(SRC_DIR)/usb/usb_hub.c \
	$(SRC_DIR)/usb/usb_storage.c \
	$(SRC_DIR)/usb/usb.c \
	$(SRC_DIR)/sd_activity_led.c \
	$(SRC_DIR)/fat_extent.c \
	$(SRC_DIR)/sd_storage.c \
	$(SRC_DIR)/block_store.c \
	$(SRC_DIR)/block_store_job.c \
	$(SRC_DIR)/sd_boot.c \
	$(SRC_DIR)/zz_config.c \
	$(SRC_DIR)/fw_update.c \
	$(SRC_DIR)/host_reboot.c \
	$(SRC_DIR)/build_id.c \
	$(SRC_DIR)/zzm_manifest.c \
	$(SRC_DIR)/zzm_runtime.c \
	$(SRC_DIR)/zzm_loader.c \
	$(SRC_DIR)/zzm_load_bench.c \
	$(SRC_DIR)/zzm_registry.c \
	$(SRC_DIR)/usb_proxy.c \
	$(SRC_DIR)/usb_proxy_diag.c \
	$(SRC_DIR)/usb_proxy_iso.c \
	$(SRC_DIR)/sdk_compression.c \
	$(SRC_DIR)/sdk_core1_reclaim.c \
	$(SRC_DIR)/lzh/extract.c \
	$(SRC_DIR)/lzh/huf.c \
	$(SRC_DIR)/lzh/dhuf.c \
	$(SRC_DIR)/lzh/shuf.c \
	$(SRC_DIR)/lzh/slide.c \
	$(SRC_DIR)/lzh/larc.c \
	$(SRC_DIR)/lzh/maketbl.c \
	$(SRC_DIR)/lzh/maketree.c \
	$(SRC_DIR)/lzh/zz9k_lzh_bitio.c \
	$(SRC_DIR)/lzh/zz9k_lzh_crcio.c \
	$(SRC_DIR)/lzh/zz9k_lzh_support.c \
	$(SRC_DIR)/lzh/zz9k_lzh_reclaim_arm.c \
	$(SRC_DIR)/lzh/sdk_decompress_lzh.c \
	$(SRC_DIR)/random_source.c \
	$(SRC_DIR)/sdk_crypto.c \
	$(SRC_DIR)/bearssl/ec_c25519_m31.c \
	$(SRC_DIR)/bearssl/ec_p256_m31.c \
	$(SRC_DIR)/bearssl/ec_curve25519.c \
	$(SRC_DIR)/bearssl/ccopy.c \
	$(SRC_DIR)/bearssl/i31_add.c \
	$(SRC_DIR)/bearssl/i31_bitlen.c \
	$(SRC_DIR)/bearssl/i31_decmod.c \
	$(SRC_DIR)/bearssl/i31_decode.c \
	$(SRC_DIR)/bearssl/i31_decred.c \
	$(SRC_DIR)/bearssl/i31_encode.c \
	$(SRC_DIR)/bearssl/i31_fmont.c \
	$(SRC_DIR)/bearssl/i31_iszero.c \
	$(SRC_DIR)/bearssl/i31_moddiv.c \
	$(SRC_DIR)/bearssl/i31_modpow.c \
	$(SRC_DIR)/bearssl/i31_modpow2.c \
	$(SRC_DIR)/bearssl/i31_montmul.c \
	$(SRC_DIR)/bearssl/i31_mulacc.c \
	$(SRC_DIR)/bearssl/i31_muladd.c \
	$(SRC_DIR)/bearssl/i31_ninv31.c \
	$(SRC_DIR)/bearssl/i31_reduce.c \
	$(SRC_DIR)/bearssl/i31_rshift.c \
	$(SRC_DIR)/bearssl/i31_sub.c \
	$(SRC_DIR)/bearssl/i31_tmont.c \
	$(SRC_DIR)/bearssl/i32_div32.c \
	$(SRC_DIR)/bearssl/rsa_i31_pkcs1_vrfy.c \
	$(SRC_DIR)/bearssl/rsa_i31_pub.c \
	$(SRC_DIR)/bearssl/rsa_pkcs1_sig_unpad.c \
	$(SRC_DIR)/bearssl/ecdsa_i31_bits.c \
	$(SRC_DIR)/bearssl/ecdsa_i31_vrfy_raw.c \
	$(SRC_DIR)/bearssl/ec_secp256r1.c \
	$(SRC_DIR)/bearssl/ec_secp384r1.c \
	$(SRC_DIR)/bearssl/ec_secp521r1.c \
	$(SRC_DIR)/bearssl/aes_ct.c \
	$(SRC_DIR)/bearssl/aes_ct_enc.c \
	$(SRC_DIR)/bearssl/aes_ct_ctr.c \
	$(SRC_DIR)/bearssl/ghash_ctmul.c \
	$(SRC_DIR)/bearssl/gcm.c \
	$(SRC_DIR)/sdk_image_stream.c \
	$(SRC_DIR)/sdk_flac_alloc.c \
	$(SRC_DIR)/sdk_audio_flac.c \
	$(SRC_DIR)/sdk_vorbis_alloc.c \
	$(SRC_DIR)/sdk_audio_vorbis.c \
	$(SRC_DIR)/sdk_audio_stream.c \
	$(SRC_DIR)/sdk_audio_stream_native.c \
	$(SRC_DIR)/audio_reduce.c \
	$(SRC_DIR)/sdk_video_stream.c \
	$(SRC_DIR)/sdk_video_mpeg2_glue.c \
	$(SRC_DIR)/sdk_media_profile.c \
	$(SRC_DIR)/sdk_media_session.c \
	$(SRC_DIR)/sdk_media_output.c \
	$(SRC_DIR)/sdk_media_subpicture.c \
	$(SRC_DIR)/sdk_media_layer.c \
	$(SRC_DIR)/sdk_video_webm_module.c \
	$(SRC_DIR)/sdk_video_yuy2.c \
	$(SRC_DIR)/sdk_jpeg.c \
	$(SRC_DIR)/jmem_zz9k.c \
	$(SRC_DIR)/sdk_surface.c \
	$(SRC_DIR)/sdk_aperture_layout.c \
	$(SRC_DIR)/mmu_page.c \
	$(SRC_DIR)/sdk_minigl_acquire.c \
	$(SRC_DIR)/sdk_mailbox.c \
	$(SRC_DIR)/zzapp_services.c \
	$(SRC_DIR)/aar_card_scale.c \
	$(SRC_DIR)/sdk_console_encode.c \
	$(SRC_DIR)/rfb/rfb_encode.c \
	$(SRC_DIR)/rfb/rfb_words.c \
	$(SRC_DIR)/watchdog.c \
	$(SRC_DIR)/newlib_compat.c \
	$(SRC_DIR)/newlib_heap.c \
	$(SRC_DIR)/sd_boot_deadline.c

ASM_SRCS = $(SRC_DIR)/zzapp_kernel_asm.S

# Object files shared by both bitstream-capability firmware images.
COMMON_OBJS = $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(C_SRCS))
COMMON_OBJS += $(patsubst $(SRC_DIR)/%.S,$(BUILD_DIR)/%.o,$(ASM_SRCS))
COMMON_OBJS += $(LZMA_SDK_BUILD)/LzmaDec.o
COMMON_OBJS += $(LZMA_SDK_BUILD)/Lzma2Dec.o
BOOTROM_TOOL = $(BUILD_DIR)/make_bootrom_image
BOOTROM_IMAGE_BIN = $(BUILD_DIR)/bootrom_image.bin
BOOTROM_IMAGE_OBJ = $(BUILD_DIR)/bootrom_image.o
COMMON_OBJS += $(BOOTROM_IMAGE_OBJ)
COMMON_OBJS += $(BSP_MMU_OBJ)
COMMON_OBJS += $(BSP_IICPS_OBJ)
COMMON_OBJS += $(BSP_SDPS_OBJ)
COMMON_OBJS += $(BSP_SDPSOPT_OBJ)
COMMON_OBJS += $(BSP_DISKIO_OBJ)
OVERLAY_HW_OBJ = $(BUILD_DIR)/overlay_hw.o
OVERLAY_HW_FALLBACK_OBJ = $(BUILD_DIR)/overlay_hw_fallback.o
OBJS = $(COMMON_OBJS) $(OVERLAY_HW_OBJ)
FALLBACK_OBJS = $(COMMON_OBJS) $(OVERLAY_HW_FALLBACK_OBJ)

# Output
TARGET = $(BUILD_DIR)/ZZ9000OS.elf
FALLBACK_TARGET = $(BUILD_DIR)/ZZ9000OS-legacy-bitstream.elf
ZZM_PACKER = $(BUILD_DIR)/zzm_pack

# The bitstream flavors and performance counter mode compile common source
# with different preprocessor inputs. Stable stamps force every source object
# to rebuild whenever a requested configuration changes, while preserving
# incremental builds of one configuration.
BUILD_CONFIG_STAMP = $(BUILD_DIR)/.minigl-rasterix
BUILD_TRANSPORT_STAMP = $(BUILD_DIR)/.minigl-rix-dma
BUILD_PERF_COUNTERS_STAMP = $(BUILD_DIR)/.zzapp-perf-counters
BUILD_SVC_PROBES_STAMP = $(BUILD_DIR)/.zzapp-svc-probes

$(BUILD_CONFIG_STAMP): FORCE
	@mkdir -p $(dir $@)
	@if test ! -f "$@" || test "$$(cat "$@")" != "$(MINIGL_RASTERIX)"; then \
		printf '%s\n' "$(MINIGL_RASTERIX)" > "$@"; \
	fi

$(BUILD_TRANSPORT_STAMP): FORCE
	@mkdir -p $(dir $@)
	@if test ! -f "$@" || test "$$(cat "$@")" != "$(MINIGL_RIX_DMA)"; then \
		printf '%s\n' "$(MINIGL_RIX_DMA)" > "$@"; \
	fi

$(BUILD_PERF_COUNTERS_STAMP): FORCE
	@mkdir -p $(dir $@)
	@if test ! -f "$@" || test "$$(cat "$@")" != "$(ZZAPP_PERF_COUNTERS)"; then \
		printf '%s\n' "$(ZZAPP_PERF_COUNTERS)" > "$@"; \
	fi

$(BUILD_SVC_PROBES_STAMP): FORCE
	@mkdir -p $(dir $@)
	@if test ! -f "$@" || test "$$(cat "$@")" != "$(ZZAPP_SVC_PROBES)"; then \
		printf '%s\n' "$(ZZAPP_SVC_PROBES)" > "$@"; \
	fi

$(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(C_SRCS)) \
$(patsubst $(SRC_DIR)/%.S,$(BUILD_DIR)/%.o,$(ASM_SRCS)) \
$(BSP_MMU_OBJ) $(BSP_IICPS_OBJ) \
$(BSP_SDPS_OBJ) $(BSP_SDPSOPT_OBJ) $(BSP_DISKIO_OBJ) \
$(OVERLAY_HW_OBJ) $(OVERLAY_HW_FALLBACK_OBJ): $(BUILD_CONFIG_STAMP) $(BUILD_TRANSPORT_STAMP) $(BUILD_PERF_COUNTERS_STAMP) $(BUILD_SVC_PROBES_STAMP)

.DEFAULT_GOAL := all

include modules/module.mk
include modules/mpeg2/module.mk
include modules/webm/module.mk
include modules/webp/module.mk


.PHONY: all clean size modules FORCE

all: $(TARGET) $(FALLBACK_TARGET) size

$(TARGET): $(SRC_DIR)/lscript.ld $(LIBJPEG_TURBO_LIB) $(LIBPNG_LIB) $(LIBFLAC_LIB) $(LIBVORBIS_LIB) $(OBJS)
	@echo 'Linking: $@'
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)
	@echo 'Done.'

$(FALLBACK_TARGET): $(SRC_DIR)/lscript.ld $(LIBJPEG_TURBO_LIB) $(LIBPNG_LIB) $(LIBFLAC_LIB) $(LIBVORBIS_LIB) $(FALLBACK_OBJS)
	@echo 'Linking: $@'
	$(CC) $(LDFLAGS) -o $@ $(FALLBACK_OBJS) $(LIBS)
	@echo 'Done.'

$(ZZM_PACKER): ../../util/zzm_pack.c $(SRC_DIR)/zzm_format.h $(SRC_DIR)/zzm_manifest.c $(SRC_DIR)/zzm_manifest.h
	@mkdir -p $(dir $@)
	$(CC_FOR_BUILD) -I$(SRC_DIR) -o $@ ../../util/zzm_pack.c $(SRC_DIR)/zzm_manifest.c
$(LIBJPEG_TURBO_LIB):
	@echo 'Building libjpeg-turbo dependency...'
	cd ../.. && bash ./build_libjpeg_turbo.sh

$(ZLIB_LIB):
	@echo 'Building zlib dependency...'
	cd ../.. && bash ./build_zlib.sh

$(LIBPNG_LIB): $(ZLIB_LIB)
	@echo 'Building libpng dependency...'
	cd ../.. && bash ./build_libpng.sh

$(LZMA_SDK_SRC)/C/LzmaDec.c:
	@echo 'Fetching LZMA SDK dependency...'
	cd ../.. && bash ./build_lzma_sdk.sh

$(LZMA_SDK_SRC)/C/Lzma2Dec.c: $(LZMA_SDK_SRC)/C/LzmaDec.c
$(LIBWEBP_DECODER_LIB): $(SRC_DIR)/webp/CMakeLists.txt $(SRC_DIR)/sdk_webp_alloc.h ../../build_libwebp.sh
	@echo 'Building libwebp decoder/demux dependency...'
	cd ../.. && bash ./build_libwebp.sh

# libwebp creates the decoder and demux archives as one unit. Make the
# demux archive wait for the sole producer, and rebuild that unit if only the
# secondary archive was removed between invocations.
$(LIBWEBP_DEMUX_LIB): $(LIBWEBP_DECODER_LIB)
	@if test ! -f "$@"; then \
		rm -f "$(LIBWEBP_DECODER_LIB)"; \
		$(MAKE) "$(LIBWEBP_DECODER_LIB)"; \
	fi
	@test -f "$@"

$(LIBMPEG2_LIB): ../../build_dvd_codecs.sh
	@echo 'Building DVD decoder dependencies (libmpeg2/liba52)...'
	cd ../.. && bash ./build_dvd_codecs.sh --arm

# build_dvd_codecs.sh creates both archives in one run; make the a52 archive
# wait for the sole producer and rebuild that unit if only the secondary
# archive was removed between invocations (same pattern as libwebp).
$(A52_LIB): $(LIBMPEG2_LIB)
	@if test ! -f "$@"; then \
		rm -f "$(LIBMPEG2_LIB)"; \
		$(MAKE) "$(LIBMPEG2_LIB)"; \
	fi
	@test -f "$@"

$(LIBFLAC_LIB): ../../build_flac.sh $(SRC_DIR)/sdk_flac_alloc.h
	@echo 'Building decoder-only libFLAC dependency...'
	cd ../.. && bash ./build_flac.sh --arm

$(LIBVORBIS_LIB): ../../build_vorbis.sh $(SRC_DIR)/sdk_vorbis_alloc.h
	@echo 'Building decoder-only libogg/Tremor dependency...'
	cd ../.. && bash ./build_vorbis.sh --arm

$(LIBVPX_LIB): ../../build_libvpx.sh $(SRC_DIR)/sdk_vorbis_alloc.h
	@echo 'Building decoder-only libvpx...'
	cd ../.. && bash ./build_libvpx.sh --arm

$(LIBOPUS_LIB): ../../build_opus.sh $(SRC_DIR)/sdk_vorbis_alloc.h
	@echo 'Building fixed-point libopus...'
	cd ../.. && bash ./build_opus.sh --arm

$(LZMA_SDK_BUILD)/LzmaDec.o: $(LZMA_SDK_SRC)/C/LzmaDec.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -o $@ $<

$(LZMA_SDK_BUILD)/Lzma2Dec.o: $(LZMA_SDK_SRC)/C/Lzma2Dec.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -o $@ $<

# --- Per-file rules ---

# The committed non-default bitstreams do not yet contain the second VDMA or
# formatter overlay logic.  Build a matched firmware image whose backend is
# compile-time disabled, so release packaging can select software composition
# without ever touching the unmapped AXI-Lite window.
$(OVERLAY_HW_FALLBACK_OBJ): $(SRC_DIR)/overlay_hw.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -UZZ_OVERLAY_HW_PRESENT -DZZ_OVERLAY_HW_PRESENT=0 \
		-MMD -MP -o $@ $<

# Override the generic MMUTable in libxil.a before either core enables the MMU.
$(BSP_MMU_OBJ): $(BSP_MMU_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CPU_FLAGS) $(INCLUDES) $(WERROR) $(EXTRA_CFLAGS) -MMD -MP -c -o $@ $<

# Use the deadline-bounded PS I2C master instead of the libxil.a member.
$(BSP_IICPS_OBJ): $(BSP_IICPS_DIR)/xiicps_master.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(BSP_IICPS_DIR) -MMD -MP -o $@ $<

# Compile the patched SDPS driver into the firmware instead of taking the
# unbounded vendor object from libxil.a. Because this object defines the
# complete driver translation unit, the archive member is not extracted.
$(BSP_SDPS_OBJ): $(BSP_SDPS_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(BSP_SDPS_DIR) -MMD -MP -o $@ $<

# Same override for the option-layer translation unit: its bus-width and
# bus-speed transfer polls are bounded for the armed boot deadline too.
$(BSP_SDPSOPT_OBJ): $(BSP_SDPSOPT_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(BSP_SDPS_DIR) -MMD -MP -o $@ $<

# Same override for the FatFs diskio layer: its card-detect wait is
# bounded for the armed boot deadline (sd_boot_deadline.h).
$(BSP_DISKIO_OBJ): $(BSP_DISKIO_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(BSP_FF_DIR) -MMD -MP -o $@ $<

$(BOOTROM_TOOL): ../../util/make_bootrom_image.c $(SRC_DIR)/bootrom_layout.h $(SRC_DIR)/bootrom.h $(SRC_DIR)/diag-code.h $(SRC_DIR)/zzsd-device.h
	@mkdir -p $(dir $@)
	$(CC_FOR_BUILD) -Wall -Wextra -Werror -std=c99 -o $@ $<

$(BOOTROM_IMAGE_BIN): $(BOOTROM_TOOL) FORCE
	$< $@

$(BOOTROM_IMAGE_OBJ): $(BOOTROM_IMAGE_BIN)
	$(OBJCOPY) -I binary -O elf32-littlearm -B arm \
		--rename-section .data=.bootrom_image,alloc,load,readonly,data,contents \
		$< $@

# ulpi.c: GCC 15 null-pointer offset UB workaround (-O0 for this file only)
$(BUILD_DIR)/usb/ulpi.o: $(SRC_DIR)/usb/ulpi.c
	@mkdir -p $(dir $@)
	$(CC) $(CPU_FLAGS) $(COMMON_FLAGS) -O0 -MMD -MP -o $@ $<

# sdk_compression.c: needs the vendored LZH decode core headers (src/lzh)
# for the upcoming LZH backend (decode_lzhuf() et al).
$(BUILD_DIR)/sdk_compression.o: $(SRC_DIR)/sdk_compression.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(SRC_DIR)/lzh -MMD -MP -o $@ $<

# U7 FLAC backend: includes libFLAC headers that exist only after the pinned
# dependency build, so the object depends on the archive (DVD codec pattern).
$(BUILD_DIR)/sdk_audio_flac.o: $(SRC_DIR)/sdk_audio_flac.c $(LIBFLAC_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -o $@ $<

# U8 Vorbis backend: includes libogg/Tremor headers that exist only after the
# pinned dependency build, so the object depends on the archive.
$(BUILD_DIR)/sdk_audio_vorbis.o: $(SRC_DIR)/sdk_audio_vorbis.c $(LIBVORBIS_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -o $@ $<

# WebM backend includes libvpx/libopus/Tremor headers from the pinned builds.
$(BUILD_DIR)/sdk_video_webm.o: $(SRC_DIR)/sdk_video_webm.c $(LIBVPX_LIB) $(LIBOPUS_LIB) $(LIBVORBIS_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -O3 -MMD -MP -o $@ $<


# Vendored LZH decode core (LHa for UNIX) + firmware I/O shim: every TU here
# includes lha.h, which does `#include <config.h>` (angle-bracket). Two flags
# are mandatory and absent from the default rule:
#   -DHAVE_CONFIG_H  : without it lha.h skips config.h entirely and falls back
#                      to <varargs.h> (a hard #error on newlib) plus fallback
#                      uid_t/gid_t/ssize_t typedefs that collide with newlib.
#   -I$(SRC_DIR)/lzh : resolves <config.h> to src/lzh/config.h. It MUST precede
#                      $(CFLAGS) because -Isrc/bearssl is already on that path
#                      and also holds a config.h — first match wins, so lzh must
#                      come first or bearssl's config would silently be used.
# Mirrors the SDK's proven `-DHAVE_CONFIG_H=1 -Itools/lha-unix` for the same core.
$(BUILD_DIR)/lzh/%.o: $(SRC_DIR)/lzh/%.c
	@mkdir -p $(dir $@)
	$(CC) -I$(SRC_DIR)/lzh -DHAVE_CONFIG_H $(CFLAGS) -MMD -MP -o $@ $<


$(BUILD_DIR)/%.o: $(SRC_DIR)/%.S
	@mkdir -p $(dir $@)
	$(CC) $(CPU_FLAGS) $(INCLUDES) $(WERROR) $(EXTRA_CFLAGS) -c -o $@ $<

# Default rule for all other files (-O2).
# -MMD emits a .d file next to the .o listing every header the source
# pulled in; we -include them below so header changes force a rebuild.
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -o $@ $<

size: $(TARGET)
	$(SIZE) $(TARGET)

clean:
	rm -rf $(BUILD_DIR)

-include $(OBJS:.o=.d) $(OVERLAY_HW_FALLBACK_OBJ:.o=.d) $(ZZM_MPEG2_OBJS:.o=.d) $(ZZM_WEBM_OBJS:.o=.d) $(ZZM_WEBP_OBJS:.o=.d)
