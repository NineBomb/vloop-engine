CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
# libdrm(KMS/gpu 平面) + libav*/libva(gpu 后端进程内解码) + libwebp(seq 后端)
PKG_GPU := $(shell pkg-config --cflags libdrm libwebp libavcodec libavutil libva libva-drm 2>/dev/null)

all: libvloopengine.a

libvloopengine.a: wall_engine.o
	ar rcs $@ $^

wall_engine.o: wall_engine.c wall_engine.h
	$(if $(strip $(PKG_GPU)),,$(error pkg-config deps missing: libdrm libwebp libavcodec libavutil libva libva-drm))
	$(CC) $(CFLAGS) $(PKG_GPU) -c wall_engine.c -o $@

clean:
	rm -f *.o *.a

.PHONY: all clean