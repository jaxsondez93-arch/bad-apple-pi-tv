#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef struct _snd_pcm snd_pcm_t;
static atomic_int stopping;
static atomic_uint_fast64_t epoch;
static void stop(int sig) { (void)sig; atomic_store(&stopping, 1); }
static void fail(const char *reason) { fprintf(stderr, "%s\n", reason); exit(1); }

static void select_page(int mailbox, unsigned y) {
    /* Firmware offsets change scan-out without reallocating the framebuffer. */
    uint32_t property[8] = {sizeof property, 0, 0x00048009, 8, 8, 0, y, 0};
    if (ioctl(mailbox, _IOWR(100, 0, char *), property) < 0 ||
        property[1] != 0x80000000u || property[6] != y)
        fail("Cannot flip the HDMI framebuffer");
}

static void present_page(int mailbox, unsigned y) {
    /* Keep the wait and the offset change together on the display processor. */
    uint32_t property[12] = {sizeof property, 0,
                             0x0004800e, 4, 0, 0,
                             0x00048009, 8, 8, 0, y, 0};
    atomic_thread_fence(memory_order_seq_cst);
    if (ioctl(mailbox, _IOWR(100, 0, char *), property) < 0 ||
        property[1] != 0x80000000u || property[10] != y)
        fail("Cannot synchronize the HDMI framebuffer");
}

static uint32_t le(const uint8_t *p, unsigned n) {
    uint32_t v = 0;
    for (unsigned i = 0; i < n; ++i) v |= (uint32_t)p[i] << (8 * i);
    return v;
}

static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static void wait_until(uint64_t ns) {
    struct timespec t = {(time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL)};
    while (!atomic_load(&stopping) && clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR) {}
}

struct soundtrack { FILE *file; unsigned rate; uint64_t frames; int once; unsigned xruns; };

static void *play_audio(void *arg) {
    struct soundtrack *song = arg;
    void *alsa = dlopen("libasound.so.2", RTLD_NOW);
    if (!alsa) fail("ALSA is required");
    int (*open_pcm)(snd_pcm_t **, const char *, int, int) = dlsym(alsa, "snd_pcm_open");
    int (*set_params)(snd_pcm_t *, int, int, unsigned, unsigned, int, unsigned) = dlsym(alsa, "snd_pcm_set_params");
    long (*write_pcm)(snd_pcm_t *, const void *, unsigned long) = dlsym(alsa, "snd_pcm_writei");
    int (*state_pcm)(snd_pcm_t *) = dlsym(alsa, "snd_pcm_state");
    int (*start_pcm)(snd_pcm_t *) = dlsym(alsa, "snd_pcm_start");
    int (*recover_pcm)(snd_pcm_t *, int, int) = dlsym(alsa, "snd_pcm_recover");
    int (*drain_pcm)(snd_pcm_t *) = dlsym(alsa, "snd_pcm_drain");
    int (*close_pcm)(snd_pcm_t *) = dlsym(alsa, "snd_pcm_close");
    if (!open_pcm || !set_params || !write_pcm || !state_pcm || !start_pcm || !recover_pcm || !drain_pcm || !close_pcm)
        fail("Missing ALSA playback API");
    snd_pcm_t *pcm;
    /* PLAYBACK, S16_LE, RW_INTERLEAVED; plughw adapts only if HDMI needs it. */
    if (open_pcm(&pcm, "plughw:0,0", 0, 0) < 0 || set_params(pcm, 2, 3, 2, song->rate, 1, 180000) < 0)
        fail("Cannot start stereo HDMI PCM");
    uint8_t pcm_data[4096 * 4];
    do {
        uint64_t remaining = song->frames;
        while (remaining && !atomic_load(&stopping)) {
            const size_t samples = remaining < 4096 ? remaining : 4096;
            const size_t bytes = fread(pcm_data, 1, samples * 4, song->file);
            if (ferror(song->file)) fail("Audio cache read failed");
            if (bytes < samples * 4) memset(pcm_data + bytes, 0, samples * 4 - bytes);
            for (size_t sent = 0; sent < samples && !atomic_load(&stopping);) {
                const long n = write_pcm(pcm, pcm_data + sent * 4, samples - sent);
                if (n < 0) {
                    if (n == -EINTR) continue;
                    if (recover_pcm(pcm, (int)n, 1) < 0) fail("HDMI PCM write failed");
                    ++song->xruns;
                } else sent += (size_t)n;
            }
            if (!atomic_load(&stopping)) {
                if (state_pcm(pcm) == 2 && start_pcm(pcm) < 0) fail("HDMI PCM did not start");
                if (!atomic_load(&epoch)) atomic_store(&epoch, now());
            }
            remaining -= samples;
        }
        if (song->once || atomic_load(&stopping)) break;
        rewind(song->file);
    } while (1);
    if (song->once && !atomic_load(&stopping)) drain_pcm(pcm);
    close_pcm(pcm);
    return NULL;
}

int main(int argc, char **argv) {
    unsigned limit = 0;
    int once = 0;
    if (argc < 3 || argc > 5) fail("Usage: play video.zframes audio.s16le [--once] [--frames=N]");
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "--once")) once = 1;
        else if (!strncmp(argv[i], "--frames=", 9)) {
            char *end;
            unsigned long value = strtoul(argv[i] + 9, &end, 10);
            if (*end || !value || value > UINT32_MAX) fail("Invalid frame limit");
            limit = (unsigned)value;
        } else fail("Unknown playback option");
    }
    FILE *video = fopen(argv[1], "rb"), *audio = fopen(argv[2], "rb");
    if (!video || !audio) fail("Cannot open the video or audio cache");
    uint8_t header[24];
    if (fread(header, 1, sizeof header, video) != sizeof header || memcmp(header, "BAP2", 4))
        fail("Invalid video cache header");
    const unsigned w = le(header+4, 2), h = le(header+6, 2), fps = le(header+8, 4);
    const unsigned den = le(header+12, 4), rate = le(header+16, 4), stored_frames = le(header+20, 4);
    const unsigned clip_frames = limit && limit < stored_frames ? limit : stored_frames;
    if (!w || !h || !fps || !den || !rate || !clip_frames) fail("Invalid media dimensions or timing");

    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    int mailbox = open("/dev/vcio", O_RDWR | O_CLOEXEC);
    if (mailbox < 0) fail("Cannot open the HDMI firmware mailbox");
    struct fb_fix_screeninfo fixed;
    struct fb_var_screeninfo screen;
    if (fd < 0 || ioctl(fd, FBIOGET_FSCREENINFO, &fixed) < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &screen) < 0)
        fail("Cannot query /dev/fb0");
    if (screen.bits_per_pixel != 8 || fixed.visual != FB_VISUAL_PSEUDOCOLOR ||
        w > screen.xres || h > screen.yres || screen.xoffset + screen.xres > fixed.line_length ||
        screen.yres_virtual < 2 * screen.yres ||
        (size_t)2 * screen.yres * fixed.line_length > fixed.smem_len)
        fail("Framebuffer needs two 8-bit indexed pages");
    uint16_t gray[256];
    for (unsigned i = 0; i < 256; ++i) gray[i] = (uint16_t)(i * 257u);
    struct fb_cmap palette = {0, 256, gray, gray, gray, NULL};
    if (ioctl(fd, FBIOPUTCMAP, &palette) < 0) fail("Cannot apply the grayscale palette");
    uint8_t *pixels = mmap(NULL, fixed.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) fail("Cannot map /dev/fb0");
    const size_t page_bytes = (size_t)screen.yres * fixed.line_length;
    memset(pixels, 0, 2 * page_bytes);
    uint8_t *image = pixels + (screen.yres - h) / 2 * fixed.line_length + (screen.xres - w) / 2;
    unsigned back = 1;
    select_page(mailbox, 0);

    void *zstd = dlopen("libzstd.so.1", RTLD_NOW);
    if (!zstd) fail("libzstd is required");
    void *(*new_context)(void) = dlsym(zstd, "ZSTD_createDCtx");
    size_t (*decompress)(void *, void *, size_t, const void *, size_t) = dlsym(zstd, "ZSTD_decompressDCtx");
    size_t (*bound)(size_t) = dlsym(zstd, "ZSTD_compressBound");
    if (!new_context || !decompress || !bound) fail("Missing zstd decoder API");
    void *ctx = new_context();
    const size_t frame_size = (size_t)w * h, cap = bound(frame_size);
    uint8_t *frame = malloc(frame_size), *compressed = malloc(cap);
    if (!ctx || !frame || !compressed) fail("Not enough memory for indexed playback");
    struct soundtrack song = {audio, rate, (uint64_t)clip_frames * den * rate / fps, once, 0};
    pthread_t sound;
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    if (pthread_create(&sound, NULL, play_audio, &song)) fail("Cannot launch the audio thread");
    printf("HDMI playback: %ux%u centered in %ux%u, %u/%u fps, %u Hz stereo, %u-frame loop, synchronized page flips\n",
           w, h, screen.xres, screen.yres, fps, den, rate, clip_frames);
    fflush(stdout);
    uint64_t start;
    while (!(start = atomic_load(&epoch)) && !atomic_load(&stopping)) wait_until(now() + 1000000);

    uint64_t total = 0, skipped = 0;
    const uint64_t frame_interval = 1000000000ULL * den;
    uint64_t last_flip = 0, long_gaps = 0;
    do {
        for (unsigned i = 0; i < clip_frames && !atomic_load(&stopping); ++i) {
            uint8_t length[4];
            if (fread(length, 1, 4, video) != 4) fail("Missing cached frame");
            const size_t packed = le(length, 4);
            if (!packed || packed > cap || fread(compressed, 1, packed, video) != packed) fail("Damaged cached frame");
            const uint64_t deadline = start + total * frame_interval / fps;
            if (now() <= deadline + frame_interval / fps) {
                if (decompress(ctx, frame, frame_size, compressed, packed) != frame_size) fail("Damaged compressed frame");
                uint8_t *draw = image + back * page_bytes;
                for (unsigned row=0; row<h; ++row) memcpy(draw + row*fixed.line_length, frame + row*w, w);
                /* Allow the next 60 Hz blank to land near the frame deadline. */
                wait_until(deadline > 7500000u ? deadline - 7500000u : deadline);
                if (atomic_load(&stopping)) break;
                present_page(mailbox, back * screen.yres);
                const uint64_t flipped = now();
                if (last_flip && flipped - last_flip > 48000000u) ++long_gaps;
                last_flip = flipped;
                back ^= 1;
            } else ++skipped;
            ++total;
            if (total == fps / den || total == 5 * fps / den || i + 1 == clip_frames) {
                printf("Frame %llu, skipped %llu, long display intervals %llu\n", (unsigned long long)total,
                       (unsigned long long)skipped, (unsigned long long)long_gaps);
                fflush(stdout);
            }
        }
        if (once || atomic_load(&stopping)) break;
        if (fseek(video, sizeof header, SEEK_SET)) fail("Cannot rewind video cache");
    } while (1);
    pthread_join(sound, NULL);
    select_page(mailbox, 0);
    close(mailbox);
    printf("Playback ended: %llu displayed frames, %llu skipped, %u audio recoveries\n",
           (unsigned long long)(total-skipped), (unsigned long long)skipped, song.xruns);
    munmap(pixels, fixed.smem_len);
    close(fd);
    return 0;
}
