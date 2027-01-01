// Run the supervisor's actual relay with private pipes and no services.
#define main supervisor_main
#include "../src/supervisor/carplay_supervisor.c"
#undef main
#include <assert.h>

static void stalled(Source *source, int output) {
    // A ready endpoint must not spin when its counterpart is blocked.
    clock_t cpu = clock();
    long long started = millis();
    assert(relay(source, output) == HEALTHY);
    assert(millis() - started >= 80);
    assert(clock() - cpu < CLOCKS_PER_SEC / 2 / 10);
}

int main(void) {
    int input[2], output[2];
    assert(!pipe2(input, O_NONBLOCK) && !pipe2(output, O_NONBLOCK));
    assert(!setenv("ALLPLAY_PIXEL_565", "1", 1));
    assert(!setenv("ALLPLAY_COMPACT_PIPE", "1", 1));
    unsigned char buffer[4096] = {0};
    Source s = {.video = input[0], .mode = QTCAR_NATIVE, .frames = 3,
                .frame = buffer, .size = 4};
    uint32_t tags[] = {
        carplay_shared_width(0, 0) | CARPLAY_SPLIT_FRAME | CARPLAY_DECODE_HARDWARE,
        1 | CARPLAY_CODEC_HEVC | CARPLAY_DECODE_HARDWARE | CARPLAY_SPLIT_FRAME,
        1024 | CARPLAY_CODEC_H264 | CARPLAY_DECODE_SOFTWARE | carplay_raw_timing(true, 100000),
        carplay_shared_width(1023, 1) | CARPLAY_CODEC_HEVC | carplay_raw_timing(true, 1234000),
        CARPLAY_WIDE | CARPLAY_SPLIT_FRAME | CARPLAY_DECODE_SOFTWARE
    };
    assert(write(input[1], tags, sizeof tags) == sizeof tags);
    stalled(&s, output[1]);
    uint32_t received[sizeof tags / sizeof tags[0]];
    assert(read(output[0], received, sizeof received) == sizeof received);
    assert(!memcmp(tags, received, sizeof tags));
    assert(s.size == 4 + 1180 * 1020 * 2 && s.sent == 4);
    while (write(output[1], buffer, sizeof buffer) > 0) {}
    assert(errno == EAGAIN);
    assert(write(input[1], buffer, sizeof buffer) == sizeof buffer);
    stalled(&s, output[1]);
    assert(s.sent == 4);
    int events[2];
    assert(!pipe2(events,O_NONBLOCK));
    s.events=events[1];
    // A dead viewer left the final 4096 bytes in the relay and a held touch.
    s.sent=s.size-sizeof buffer;
    assert(reset_view(&s));
    assert(s.size==4 && !s.used && !s.sent);
    assert(read(events[0],buffer,sizeof buffer)==11 && !memcmp(buffer,"cancel 0 0\n",11));
    assert(read(input[0],buffer,sizeof buffer)<0 && errno==EAGAIN);
    assert(carplay_payload_bytes(1920, true, true, true, false, false) == 1180 * 1020 * 4);
    assert(carplay_payload_bytes(1920, true, true, false, true, true) == 1920 * 1080 * 4);
    assert(carplay_payload_bytes(1920, true, false, true, true, false) == 1920 * 1080 * 2);
    return 0;
}
