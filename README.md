# Bad Apple!! on Raspberry Pi TV

Credits-free HDMI loop tested on a Raspberry Pi 3 Model B with Alpine Linux (aarch64), the legacy Raspberry Pi framebuffer, and HDMI ALSA at `plughw:0,0`. Plays the 1444×1080 monochrome video at 29.97 fps with stereo PCM. The clip loops after 3:37.617, after the song and before the credits.

## Run the release on the Pi

Download and extract `bad-apple-pi-tv-aarch64-musl.tar.gz` from the [latest release](../../releases/latest). It contains `play`, `video.zframes`, and `audio.s16le`. Run these commands as root from a local console or SSH session on an Alpine Pi configured for the legacy framebuffer:

```sh
apk add alsa-lib zstd-libs
modprobe snd_bcm2835 enable_hdmi=1
fbset -fb /dev/fb0 -g 1920 1080 1920 2160 8
/lib/ld-musl-aarch64.so.1 ./play video.zframes audio.s16le
```

The player takes over `/dev/fb0`; stop it with Ctrl+C. It requires `/dev/vcio` and is not a desktop or DRM/KMS player. Use `--once` to play just once. To use the original full-length source with no credits, pass `--frames=6522`.

## Build from source

On the Pi, build with `cc -O3 -Wall -Wextra -Werror play.c -o play -pthread -ldl`. Run `python3 cache.py badapple.mp4 media` on a machine with FFmpeg, Python 3, and libzstd. The cache generator expects the 1444×1080, 30000/1001 fps source; the original MP4 is not in this repository. Copy the generated cache files to the Pi.

```sh
./play media/video.zframes media/audio.s16le --frames=6522
```

Animation and music: *Bad Apple!! feat. nomico*. This is an unofficial fan project and does not claim ownership of the original media.
