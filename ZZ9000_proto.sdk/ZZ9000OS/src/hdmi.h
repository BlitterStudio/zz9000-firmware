#include "zz_video_modes.h"

/* Keep the transmitter dark while a new formatter/pixel-clock mode is being
 * programmed, then expose the signal only after the clock has locked. */
void hdmi_ctrl_prepare_mode(struct zz_video_mode *mode);
void hdmi_ctrl_enable_output(void);

/* Request 48 kHz stereo from the transmitter's I2S pins, in HDMI mode. The
 * caller has already checked that the bitstream can feed them. Without a
 * request the output is DVI and gets no audio writes. Call before the first
 * mode set: it takes effect when a mode is next programmed. */
void hdmi_audio_configure(int requested);

/* Whether the DSP drives the I2S pins with the wanted mix. Zero mutes; nonzero
 * loads the audio setup and unmutes without retraining the video. Call from
 * foreground code after the interrupt controller is set up; it holds off the
 * video interrupt itself. */
void hdmi_audio_codec_ready(int ready);

/* Runtime counterpart of codec_ready(1) after codec_ready(0). One write
 * per call. Returns nonzero when done, including a failed HDMI send. */
int hdmi_audio_rearm_step(void);
