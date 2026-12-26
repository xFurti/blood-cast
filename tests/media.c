// Exercise private media helpers without opening a monitor or injecting OS input.
#include "bc_engine.c"
#include <assert.h>

static void check_wheel(void) {
    int events[2];
    assert(pipe(events) == 0);
    g_bc.uinput_fd = events[1];
    g_bc.cfg.input_mode = 1;
    g_bc.hires_wheel = true;
    for (int i = 0; i < 4; ++i) {
        assert(inject_locked("{\"t\":\"wheel\",\"v120\":30}") == 0);
    }
    assert(inject_locked("{\"t\":\"wheel\",\"dy\":-1}") == 0);
    close(events[1]);
    g_bc.uinput_fd = -1;
    struct input_event ev;
    int high = 0, legacy = 0, syncs = 0;
    while (read(events[0], &ev, sizeof(ev)) == sizeof(ev)) {
        if (ev.type == EV_SYN) ++syncs;
        if (ev.code == REL_WHEEL_HI_RES) {
            assert(ev.value == (high < 4 ? 30 : -120));
            ++high;
        }
        if (ev.code == REL_WHEEL) {
            assert(ev.value == (legacy == 0 ? 1 : -1));
            ++legacy;
        }
    }
    assert(syncs == 5 && high == 5 && legacy == 2);
    close(events[0]);
}

int main(void) {
    struct timespec t = {7, 1000000};
    t = shift_ns(t, -2000000);
    assert(t.tv_sec == 6 && t.tv_nsec == 999000000);
    t = shift_ns(t, 2000000);
    assert(t.tv_sec == 7 && t.tv_nsec == 1000000);

    struct timespec early = {7, 0};
    struct timespec due = advance_tick(t, early, 8000000);
    assert(due.tv_nsec == 9000000);
    struct timespec capped = advance_tick(due, early, 8000000);
    assert(capped.tv_nsec == 12000000);
    struct timespec late = {7, 40000000};
    due = advance_tick(due, late, 8000000);
    assert(due.tv_nsec == 48000000);

    g_bc.pending_input_us = 100;
    assert(input_to_send(90, 110) == 0);
    assert(input_to_send(115, 130) == 30);
    assert(input_to_send(150, 170) == 0);

    const char *sdp = "v=0\r\na=rtpmap:102 H264/90000\r\na=fmtp:102 packetization-mode=1\r\n"
                      "a=rtpmap:119 H265/90000\r\n";
    assert(offered_pt(sdp, "H264") == 102 && offered_pt(sdp, "H265") == 119);
    assert(offered_pt(sdp, "opus") < 0);

    int pin = bc_pairing_pin();
    assert(pin >= 100000 && pin <= 999999);
    receiver_report("{\"jitter_ms\":3,\"buffer_target_ms\":19,\"buffer_min_ms\":null}");
    assert(strcmp(g_bc.receiver, "{\"jitter_ms\":3.00,\"buffer_target_ms\":19.00}") == 0);
    receiver_report("{\"fps\":118.97,\"lost\":0,\"rtt_ms\":null,\"dropped\":-nan}");
    assert(strcmp(g_bc.receiver, "{\"fps\":118.97,\"lost\":0.00}") == 0);
    check_wheel();
    assert(g_bc.pending_input_us > 0);
    puts("Media checks passed");
}
