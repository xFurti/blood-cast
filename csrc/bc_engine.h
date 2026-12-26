#ifndef BC_ENGINE_H
#define BC_ENGINE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void bc_input_area(double x, double y, double w, double h);
int32_t bc_wait_read(int32_t fd, int32_t ms);
int32_t bc_pairing_pin(void);
int32_t bc_token(uint8_t *out, size_t size);
int32_t bc_expired(void);

// Lifecycle
int32_t bc_init(void);
void bc_shutdown(void);

// Detect available encoders and DRM render nodes; writes JSON into out_buf, returns length or <0
int32_t bc_detect_encoders(uint8_t *out_buf, size_t out_cap);

// Start or reconfigure streaming parameters
// encoder_mode: 0=auto (Intel VAAPI -> NVENC -> x264), 1=vaapi, 2=nvenc, 3=x264
// codec_mode:   0=h264, 1=hevc
// input_mode:   0=touch, 1=trackpad, 2=view_only
int32_t bc_session_configure(
    const char *monitor_name,
    int32_t width,
    int32_t height,
    int32_t fps,
    int32_t bitrate_kbps,
    int32_t codec_mode,
    int32_t encoder_mode,
    int32_t damage_only,
    int32_t audio_enabled,
    int32_t audio_bitrate_kbps,
    int32_t input_mode,
    int32_t zero_copy
);

// Handle WebRTC SDP offer from browser; gathers LAN ICE candidates and writes JSON answer into out_buf
// Returns bytes written, or <0 on error
int32_t bc_webrtc_offer(const char *offer_sdp, uint8_t *out_buf, size_t out_cap);

// Stop active WebRTC session & capture/encode threads (idle = 0% CPU/GPU)
void bc_session_stop(void);

// Force an immediate IDR keyframe
void bc_request_keyframe(void);

// Inject input event JSON (also called automatically by WebRTC DataChannel)
int32_t bc_inject_input(const char *event_json);

// Query live telemetry JSON into out_buf; returns bytes written
int32_t bc_get_stats(uint8_t *out_buf, size_t out_cap);

// Returns 1 if a client WebRTC peer is currently connected, else 0
int32_t bc_is_connected(void);

#ifdef __cplusplus
}
#endif

#endif // BC_ENGINE_H
