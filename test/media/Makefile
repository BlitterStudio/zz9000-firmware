CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror -std=c99
FIRMWARE_SRC := ../../ZZ9000_proto.sdk/ZZ9000OS/src
WEBM_MODULE_SRC := $(FIRMWARE_SRC)/../modules/webm

.PHONY: test clean

test: build/media_session_test build/video_stream_test \
	build/media_overlay_source_test build/overlay_present_test \
	build/media_output_test build/media_shared_output_test \
	build/media_subpicture_test build/media_layer_test \
	build/subpic_tool_roundtrip_test
	build/media_output_test
	build/media_subpicture_test
	build/subpic_tool_roundtrip_test
	build/media_layer_test
	build/media_shared_output_test
	build/media_session_test
	build/video_stream_test
	build/media_overlay_source_test \
		$(FIRMWARE_SRC)/sdk_media_session.c $(FIRMWARE_SRC)/overlay.c \
		$(FIRMWARE_SRC)/video.c
	build/overlay_present_test

build/media_session_test: media_session_test.c \
	$(FIRMWARE_SRC)/sdk_media_session.c \
	$(FIRMWARE_SRC)/sdk_media_session.h \
	$(FIRMWARE_SRC)/sdk_media_layer.c \
	$(FIRMWARE_SRC)/sdk_media_layer.h \
	$(FIRMWARE_SRC)/sdk_media_subpicture.c \
	$(FIRMWARE_SRC)/card_pool.c $(FIRMWARE_SRC)/card_pool.h \
	$(FIRMWARE_SRC)/sdk_smp_lock.c \
	$(FIRMWARE_SRC)/sdk_media_output.c \
	$(FIRMWARE_SRC)/sdk_media_output.h \
	$(FIRMWARE_SRC)/sdk_mailbox.h \
	$(FIRMWARE_SRC)/overlay_path.h \
	$(FIRMWARE_SRC)/sdk_media_profile.h \
	$(FIRMWARE_SRC)/sdk_media_profile.c \
	$(FIRMWARE_SRC)/sdk_video_yuy2.c \
	$(FIRMWARE_SRC)/sdk_video_yuy2.h \
	$(FIRMWARE_SRC)/sdk_video_stream.h
	mkdir -p build
	$(CC) $(CFLAGS) -DSDK_MEDIA_HOST_TEST=1 -I$(FIRMWARE_SRC) -o $@ \
		media_session_test.c $(FIRMWARE_SRC)/sdk_media_session.c \
		$(FIRMWARE_SRC)/sdk_media_layer.c \
		$(FIRMWARE_SRC)/sdk_media_subpicture.c \
		$(FIRMWARE_SRC)/card_pool.c $(FIRMWARE_SRC)/sdk_smp_lock.c \
		$(FIRMWARE_SRC)/sdk_media_output.c \
		$(FIRMWARE_SRC)/sdk_media_profile.c \
		$(FIRMWARE_SRC)/sdk_video_yuy2.c

# The layer manager runs against the real card pool and the real engine.
build/media_layer_test: media_layer_test.c \
	$(FIRMWARE_SRC)/sdk_media_layer.c $(FIRMWARE_SRC)/sdk_media_layer.h \
	$(FIRMWARE_SRC)/sdk_media_subpicture.c \
	$(FIRMWARE_SRC)/sdk_media_subpicture.h \
	$(FIRMWARE_SRC)/card_pool.c $(FIRMWARE_SRC)/card_pool.h \
	$(FIRMWARE_SRC)/sdk_smp_lock.c $(FIRMWARE_SRC)/sdk_mailbox.h
	mkdir -p build
	$(CC) $(CFLAGS) -DSDK_MEDIA_HOST_TEST=1 -I$(FIRMWARE_SRC) -o $@ \
		media_layer_test.c $(FIRMWARE_SRC)/sdk_media_layer.c \
		$(FIRMWARE_SRC)/sdk_media_subpicture.c \
		$(FIRMWARE_SRC)/card_pool.c $(FIRMWARE_SRC)/sdk_smp_lock.c

# The subpicture engine is pure computation; the test builds it on its own
# and, with --bench, prints the decode and blend cost on the host.
build/media_subpicture_test: media_subpicture_test.c \
	$(FIRMWARE_SRC)/sdk_media_subpicture.c \
	$(FIRMWARE_SRC)/sdk_media_subpicture.h
	mkdir -p build
	$(CC) $(CFLAGS) -I$(FIRMWARE_SRC) -o $@ media_subpicture_test.c \
		$(FIRMWARE_SRC)/sdk_media_subpicture.c

# Units built by the zz9k-subpic tool's encoder decode back through the
# engine; the tool's logic header is SDK code with its own include paths.
build/subpic_tool_roundtrip_test: subpic_tool_roundtrip_test.c \
	$(FIRMWARE_SRC)/sdk_media_subpicture.c \
	$(FIRMWARE_SRC)/sdk_media_subpicture.h \
	../../sdk/tools/zz9k-subpic-logic.h
	mkdir -p build
	$(CC) $(CFLAGS) -I$(FIRMWARE_SRC) -I../../sdk/tools -I../../sdk/include \
		-o $@ subpic_tool_roundtrip_test.c \
		$(FIRMWARE_SRC)/sdk_media_subpicture.c

# The converter is pure computation; the test builds it on its own and, with
# --bench, prints the cost per picture on the host.
build/media_output_test: media_output_test.c \
	$(FIRMWARE_SRC)/sdk_media_output.c $(FIRMWARE_SRC)/sdk_media_output.h \
	$(FIRMWARE_SRC)/sdk_media_subpicture.c \
	$(FIRMWARE_SRC)/sdk_media_subpicture.h \
	$(FIRMWARE_SRC)/sdk_mailbox.h
	mkdir -p build
	$(CC) $(CFLAGS) -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast \
		-I$(FIRMWARE_SRC) -I../../sdk/include -o $@ media_output_test.c \
		$(FIRMWARE_SRC)/sdk_media_output.c \
		$(FIRMWARE_SRC)/sdk_media_subpicture.c

build/media_shared_output_test: media_shared_output_test.c \
	$(FIRMWARE_SRC)/sdk_media_session.c \
	$(FIRMWARE_SRC)/sdk_media_session.h \
	$(FIRMWARE_SRC)/sdk_media_output.c \
	$(FIRMWARE_SRC)/sdk_media_output.h \
	$(FIRMWARE_SRC)/sdk_mailbox.h \
	$(FIRMWARE_SRC)/overlay_path.h \
	$(FIRMWARE_SRC)/sdk_media_profile.c \
	$(FIRMWARE_SRC)/sdk_video_yuy2.c \
	$(FIRMWARE_SRC)/sdk_media_layer.c $(FIRMWARE_SRC)/sdk_media_layer.h \
	$(FIRMWARE_SRC)/sdk_media_subpicture.c \
	$(FIRMWARE_SRC)/card_pool.c $(FIRMWARE_SRC)/sdk_smp_lock.c \
	$(FIRMWARE_SRC)/sdk_video_stream.h
	mkdir -p build
	$(CC) $(CFLAGS) -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast \
		-DSDK_MEDIA_HOST_TEST=1 -DSDK_MEDIA_PUBLISH_TEST=1 \
		-I$(FIRMWARE_SRC) -o $@ \
		media_shared_output_test.c $(FIRMWARE_SRC)/sdk_media_session.c \
		$(FIRMWARE_SRC)/sdk_media_output.c \
		$(FIRMWARE_SRC)/sdk_media_profile.c \
		$(FIRMWARE_SRC)/sdk_video_yuy2.c \
		$(FIRMWARE_SRC)/sdk_media_layer.c \
		$(FIRMWARE_SRC)/sdk_media_subpicture.c \
		$(FIRMWARE_SRC)/card_pool.c $(FIRMWARE_SRC)/sdk_smp_lock.c

build/video_stream_test: video_stream_test.c mock/xil_cache.h \
	$(FIRMWARE_SRC)/sdk_video_stream.c \
	$(WEBM_MODULE_SRC)/webm_parse.c $(FIRMWARE_SRC)/webm_parse.h \
	$(FIRMWARE_SRC)/sdk_video_stream.h \
	$(FIRMWARE_SRC)/sdk_video_backend.h \
	$(FIRMWARE_SRC)/sdk_mailbox.h \
	$(FIRMWARE_SRC)/card_pool.c $(FIRMWARE_SRC)/card_pool.h
	mkdir -p build
	$(CC) $(CFLAGS) -DSDK_VIDEO_HOST_TEST=1 -Imock \
		-I$(FIRMWARE_SRC) -o $@ video_stream_test.c \
		$(FIRMWARE_SRC)/sdk_video_stream.c \
		$(WEBM_MODULE_SRC)/webm_parse.c $(FIRMWARE_SRC)/card_pool.c \
		$(FIRMWARE_SRC)/sdk_smp_lock.c

build/media_overlay_source_test: media_overlay_source_test.c \
	$(FIRMWARE_SRC)/video.c
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ media_overlay_source_test.c

# overlay.c stores 32-bit card addresses in pointers; the host build only
# exercises its state machine, so the truncating casts are expected.
build/overlay_present_test: overlay_present_test.c mock/xil_cache.h \
	$(FIRMWARE_SRC)/overlay.c $(FIRMWARE_SRC)/overlay.h \
	$(FIRMWARE_SRC)/sdk_internal_completion.h \
	$(FIRMWARE_SRC)/sdk_media_layer.c $(FIRMWARE_SRC)/sdk_media_layer.h \
	$(FIRMWARE_SRC)/sdk_media_subpicture.c \
	$(FIRMWARE_SRC)/sdk_media_subpicture.h
	mkdir -p build
	$(CC) $(CFLAGS) -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast \
		-DSDK_MEDIA_HOST_TEST=1 -DSDK_VIDEO_HOST_TEST=1 -Imock \
		-I$(FIRMWARE_SRC) -o $@ overlay_present_test.c \
		$(FIRMWARE_SRC)/overlay.c $(FIRMWARE_SRC)/sdk_media_subpicture.c

clean:
	rm -rf build
