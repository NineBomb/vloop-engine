/*
 * wall_engine.c - 轻量 Linux 动态壁纸引擎 (v48 从 fbmon.c 拆出; 搬移代码行为零变化)
 *
 * v33: 动态壁纸 (启动一次性解码 → 内存帧缓存 → 时间索引循环; 毛玻璃面板由宿主做)
 * 现代壁纸引擎做法 (Wallpaper Engine/Lively/mpv): **启动时把视频一次性解码进 RAM 帧缓存, 之后纯内存循环**——
 * 运行时无解码器、无管道、无队列:
 *   循环 = 索引回绕 (零停顿, 根治 v32「每循环开头卡一下」+ 占用尖峰低谷);
 *   帧率 = 时间驱动 (帧索引 = 已用时×fps, 精确 24fps, 不受 select 心跳量化影响);
 *   运行 CPU = 仅宿主合成 (ffmpeg 填完即退, 省 ~20% 一核); GPU VCN 回 idle。
 * 填充: ffmpeg -hwaccel vaapi ... -vf hflip,scale=CW:CH,format=nv12 -f rawvideo - 逐帧读入可增长缓存
 *   (每帧 CW×CH NV12; hflip+scale 在填充时一次做完)。缓存分辨率 = 屏幕 >> wall_shift,
 *   **VLOOP_WALL_SCALE=1/2/4 → 全/半/1-4 分辨率, 默认半 (1280×800): 241 帧 × 1.5MB ≈ 370MB**
 *   (v33.1: 用户嫌 1.47GB 大 → 降 4×; 毛玻璃清晰度不变——它本就降到 640×400; 缝隙条带略软)。
 * 合成 (v37): 面板 = 宿主半透明 α-混壁纸; 壁纸全屏 blit (wall_blit_rect 缓存像素驱动, k×k 块复制)。
 * VLOOP_WALLPAPER=1 启用; 设置菜单「显示」切换播放 (缓存保留, 重开不重解码)。
 * VRAM 取舍: 填充后 ffmpeg 退出 → 解码面释放 → VRAM 回 ~210M (换零停顿循环/低功耗/精确帧率)。
 *
 * v48 拆文件改名约定: fb_xres/fb_yres/fb_line → we_xres/we_yres/we_line;
 * kms_fd/kms_crtc → we_kms_fd/we_kms_crtc; g_screen_off → we_screen_off;
 * g_dirty_req (宿主重绘旗) → we_seq (序号, 宿主轮询); to_native → we_to_native; now_ms → we_now_ms;
 * blit/proc 的 fbw → 显式 dst 参数 (宿主每帧传自己的影子缓冲)。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <syslog.h>
#include <pthread.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <webp/encode.h>
#include <webp/decode.h>
#include "wall_engine.h"

/* ---------------- 引擎私有状态 ---------------- */
#define WALL_FFMPEG     "/usr/bin/ffmpeg"
static int      we_xres = 0, we_yres = 0, we_line = 0;
static int      we_rs = 16, we_gs = 8, we_bs = 0;   /* 宿主影子缓冲通道位移 (set_dims) */
static int      we_kms_fd = -1, we_kms_crtc = -1;
static int      we_screen_off = 0;
static unsigned we_seq = 0;                         /* 帧/重绘序号: 宿主轮询置 dirty */
static int      we_env_done = 0;

static inline unsigned we_to_native(unsigned c) {
    /* 恒带 α=255 — XRGB 扫描忽略 α 字节(无害); ARGB UI 平面要用 */
    return (((c >> 16) & 0xff) << we_rs) | (((c >> 8) & 0xff) << we_gs) | ((c & 0xff) << we_bs) | 0xff000000u;
}
static long we_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static int      wall_enabled = -1;        /* -1 未定 / 0 不可用 / 1 可用 */
static int      wall_on = 0;              /* 播放中 */
static int      g_wall_ready = 0;         /* 缓存有帧且呈现已开始 */
static int      g_panel_blend = 1;        /* 1=面板逐像素 α-混壁纸 (v36) / 0=面板实色无效果 (测壁纸层地板) */
static int      g_wall_only = 0;          /* v40: VLOOP_WALLONLY=1 — 宿主监视全关, 纯壁纸满屏 (隔离壁纸质量用) */
static int      wall_fps = 24;
static unsigned char *wall_cache = NULL;  /* 帧缓存 (可增长; wall_ncache × wall_fsize) */
static unsigned wall_ncache = 0;          /* 缓存帧数 */
static long     wall_t0 = 0;              /* 播放时间原点 ms (时间驱动帧索引) */
static unsigned wall_idx = 0;             /* 当前帧索引 */
static unsigned char *wall_frame = NULL;  /* 当前呈现帧指针 (= wall_cache + idx*wall_fsize) */
static unsigned wall_fsize = 0;
static int      wall_shift = 1;             /* 缓存分辨率 = 屏幕 >> wall_shift (v33.1: 默认 1=半分辨率, RAM 降 4×) */
static unsigned wall_cw = 0, wall_ch = 0;  /* 缓存帧尺寸 (VLOOP_WALL_SCALE=1/2/4 → shift 0/1/2) */
/* v44: 主流三后端 VLOOP_WALL_BACKEND=cache|stream|seq|proc (默认 cache=现状) */
static int      wall_backend = 0;            /* 0 全缓存 1 流式硬解 2 帧序列压缩存RAM 3 程序化星空 5 gpu 双平面 */
static int      wall_pipe = -1;              /* stream: ffmpeg rawvideo 管道 (非阻塞) */
static size_t   wall_part = 0;              /* stream: 半帧累积字节 */
static unsigned char *wall_sbuf = NULL;      /* stream/seq: 单帧 rgb24 缓冲 */
static unsigned char **seq_buf = NULL;       /* seq: WebP 压缩帧数组 (压缩存 RAM、用时解压) */
static size_t   *seq_len = NULL;
static unsigned seq_n = 0;
static unsigned long g_wall_renders = 0; /* 合成壁纸的渲染计数 (诊断) */
static char     wall_path[256] = "/usr/local/share/vloop-engine/wallpaper.mp4";

/* ---------------- v46: gpu 后端 (VLOOP_GPU=1) 状态 ----------------
 * 视频平面(NV12/P010): 进程内 libavcodec VAAPI 解码 → vaExportSurfaceHandle
 * (DRM_PRIME_2) → drmPrimeFDToHandle → plain drmModeAddFB2(变体 B) → setplane
 * 硬件放大全屏。UI 平面(ARGB8888): 影子 premultiplied α → BO → setplane 硬件混。
 * 解码面驻 VRAM 分区空位(12 面池 ≈47MB)。primary 保持现状。 */
static int            gpu_on = 0;                 /* 1 = 双平面呈现已生效 */
static int            gpu_want = 0;               /* VLOOP_GPU=1 意图 (wall_engine_init 解析) */
static uint32_t       gpu_ui_plane = 0, gpu_video_plane = 0;
static uint32_t       gpu_ui_fb[2] = { 0, 0 }, gpu_ui_hnd[2] = { 0, 0 };
static unsigned char *gpu_ui_map[2] = { MAP_FAILED, MAP_FAILED };
static unsigned long  gpu_ui_sz = 0;
static int            gpu_ui_cur = 0;   /* v48.30: 当前扫描的前板; 绘制走背板, setplane 原子切换 */
static VADisplay      gpu_dpy = NULL;
static pthread_t      gpu_thr;
static volatile int   gpu_run = 0;                /* 解码线程运行中 */

/* ---------------- env (早期) ---------------- */
void wall_engine_init(void) {
    if (we_env_done) return;
    we_env_done = 1;
    const char *pb = getenv("VLOOP_PANEL_BLEND");
    if (pb && pb[0] == '0') g_panel_blend = 0;
    const char *wo = getenv("VLOOP_WALLONLY");
    if (wo && wo[0] == '1') g_wall_only = 1;
    const char *f = getenv("VLOOP_WALLFPS");
    if (f) { int v = atoi(f); if (v >= 1 && v <= 60) wall_fps = v; }
    const char *p = getenv("VLOOP_WALLPAPER_FILE");
    if (p && p[0]) snprintf(wall_path, sizeof wall_path, "%s", p);
    const char *gp = getenv("VLOOP_GPU");
    gpu_want = gp && gp[0] && strcmp(gp, "0") != 0;      /* v46: gpu 后端意图 */
    /* v44: 主流三后端 VLOOP_WALL_BACKEND=cache|stream|seq|proc */
    const char *bk = getenv("VLOOP_WALL_BACKEND");
    if (bk) {
        if (!strcmp(bk, "stream")) wall_backend = 1;
        else if (!strcmp(bk, "seq")) wall_backend = 2;
        else if (!strcmp(bk, "proc")) wall_backend = 3;
        else if (!strcmp(bk, "intra")) wall_backend = 4;   /* v44.1: 预烘低压缩资产+流式 */
    }
    /* 缓存分辨率 (v33.1): VLOOP_WALL_SCALE=1/2/4 → 全/半/1-4 分辨率。默认半 (RAM 降 4×, 毛玻璃清晰度不变——
       它本就降到 640×400; 缝隙条带略软, 可接受)。 */
    const char *sc = getenv("VLOOP_WALL_SCALE");
    wall_shift = 1;
    if (sc) { int v = atoi(sc); if (v == 1) wall_shift = 0; else if (v == 4) wall_shift = 2; }
}

void wall_engine_set_dims(int xres, int yres, int line, int rs, int gs, int bs) {
    we_xres = xres; we_yres = yres; we_line = line;
    we_rs = rs; we_gs = gs; we_bs = bs;
}

/* KMS attach 之后: 后端裁决 (gpu 优先/真回退)、素材检查、缓存尺寸; 1=可用 */
int wall_engine_finalize(void) {
    wall_enabled = 0;
    const char *e = getenv("VLOOP_WALLPAPER");
    if (!e || e[0] != '1') return 0;
    if ((!gpu_want || !gpu_on) && access(WALL_FFMPEG, X_OK) != 0) return 0;   /* v46: gpu 不需要 ffmpeg; v46.1: gpu 失败回退缓存后端时仍需要 */
    if (access(wall_path, R_OK) != 0) return 0;
    if (gpu_want) wall_backend = gpu_on ? 5 : 0;          /* v46: gpu 后端优先; v46.1: gpu 初始化失败 → 真回退缓存后端 (软解, 不依赖 VA) */
    wall_cw = we_xres >> wall_shift;
    wall_ch = we_yres >> wall_shift;
    wall_fsize = wall_cw * wall_ch * 3;   /* v42: RGB24 缓存 */
    wall_enabled = 1;
    return 1;
}

int wall_engine_wants_gpu(void) { return gpu_want; }

/* 一次性填充: ffmpeg 单遍 (无 -re/-stream_loop) 解码全部帧 → 可增长缓存; 阻塞读 (启动调一次, ~1-2s)。
   返回帧数, 0=失败。hflip+scale 在此每帧一次做完。 */
static unsigned wall_fill(void) {
    int pfd[2];
    if (pipe(pfd) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return 0; }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        close(pfd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 2); close(dn); }
        char vf[160];
        /* v39: cover 裁剪消 16:9→16:10 的竖向拉伸变形; lanczos 锐化; in_color_matrix=bt709
           (视频 10-bit HEVC 未标色彩空间, 运行时 601 系数曾致「黑白」偏色); format=rgb24 把
           YUV→RGB 移出热路径 (bench_v39: 7.7→1.4 ms/帧) */
        unsigned sw = (wall_ch * 16) / 9;
        /* v42: 缓存 RGB24 (本机 ffmpeg NV12 输出必丢色度, rgb24 输出保色 — c1/vf1 实证);
           cover 裁剪消 16:9→16:10 拉伸; 色彩矩阵 bt709 在 swscale 一次做完 */
        if (sw > wall_cw)
            snprintf(vf, sizeof vf, "hflip,scale=%u:%u:flags=lanczos:in_color_matrix=bt709,crop=%u:%u:%u:0,format=rgb24",
                     sw, wall_ch, wall_cw, wall_ch, (sw - wall_cw) / 2);
        else
            snprintf(vf, sizeof vf, "hflip,scale=%u:%u:flags=lanczos:in_color_matrix=bt709,format=rgb24", wall_cw, wall_ch);
        /* v42.1: 软解 + -threads 1 — 灰屏根因 = HEVC 10-bit 解码的帧线程竞态丢色度
           (单帧恒有色, 多帧随机灰; -threads 1 后 3 帧 VAVG 131.9 稳定)。
           软解 241 帧为启动一次性 burst, 单线程数秒可接受 */
        execl(WALL_FFMPEG, "ffmpeg",
              "-nostdin", "-loglevel", "error", "-threads", "1",
              "-i", wall_path, "-vf", vf, "-f", "rawvideo", "-",
              (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    size_t cap = 128u * 1024 * 1024;               /* 可增长: 起 128MB, 翻倍。v39: 必须 size_t —
                                       unsigned 在 2048MB×2=4GB 溢出归 0 → realloc(ptr,0) 释放整块
                                       缓存剩空块, RGB24 缓存(12.3MB/帧)正好踩中: 第 166 帧起写飞,
                                       首次 blit 读即 SIGSEGV (core 实证) */
    wall_cache = malloc(cap);
    if (!wall_cache) { close(pfd[0]); kill(pid, SIGKILL); waitpid(pid, NULL, 0); return 0; }
    unsigned n = 0;
    for (;;) {
        if ((size_t)(n + 1) * wall_fsize > cap) {
            cap *= 2;
            unsigned char *nc = realloc(wall_cache, cap);
            if (!nc) break;
            wall_cache = nc;
        }
        unsigned char *dst = wall_cache + (size_t)n * wall_fsize;
        ssize_t got = 0;
        while (got < (ssize_t)wall_fsize) {         /* 阻塞读满一帧 */
            ssize_t r = read(pfd[0], dst + got, wall_fsize - (size_t)got);
            if (r <= 0) break;
            got += r;
        }
        if (got < (ssize_t)wall_fsize) break;       /* EOF / 残帧 */
        n++;
    }
    close(pfd[0]);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return n;
}

/* 壁纸 blit (v39): 缓存已是 RGB24 (填充期转换), 运行时只做 3→4 字节展开 + k×k 块复制
   (k = 1<<wall_shift)。旧运行时 NV12→RGB 实测 7.7 ms/帧; 展开形态 1.4 ms (bench_v39 b4)。
   矩形裁剪到屏幕内; k=1 (VLOOP_WALL_SCALE=1) 时退化为 1:1 展开。dst = 宿主影子缓冲。 */
static void wall_blit_rect(int x0, int y0, int w, int h, unsigned char *dst) {
    const unsigned cw = wall_cw;
    const int shf = wall_shift;
    const int k = 1 << shf;
    const unsigned char *rf = wall_frame;
    {   /* v40: 首帧 blit 运行时事实 — 排「灰屏」用, 只打一次 */
        static int logged = 0;
        if (!logged) {
            logged = 1;
            syslog(LOG_INFO, "[wall] blit0 rf=%p cache=%p off=%ld idx=%u fsize=%u cw=%u ch=%u shf=%d line=%d",
                   (const void *)rf, (const void *)wall_cache,
                   (long)(rf ? (const unsigned char *)rf - wall_cache : -1L),
                   wall_idx, wall_fsize, wall_cw, wall_ch, wall_shift, we_line);
        }
    }
    if (x0 < 0) { w += x0; x0 = 0; }
    if (y0 < 0) { h += y0; y0 = 0; }
    if (x0 + w > we_xres) w = we_xres - x0;
    if (y0 + h > we_yres) h = we_yres - y0;
    if (w <= 0 || h <= 0) return;
    const int cx0 = x0 >> shf, cx1 = (x0 + w - 1) >> shf;
    const int cy0 = y0 >> shf, cy1 = (y0 + h - 1) >> shf;
    const int x1 = x0 + w, y1 = y0 + h;
    for (int cy = cy0; cy <= cy1 && cy < (int)wall_ch; cy++) {
        const unsigned char *src = rf + (size_t)cy * cw * 3;
        for (int cx = cx0; cx <= cx1 && cx < (int)cw; cx++) {
            const unsigned char *s = src + (size_t)cx * 3;
            /* v43: 内部约定 R 在 bits16-23 (fillr/面板色同), 缓存 RGB24 的 R 字节须放 bits16 —
               v42 写成 R@0 会令 to_native 后红蓝互换 */
            const unsigned p = ((unsigned)s[0] << 16) | ((unsigned)s[1] << 8) | (unsigned)s[2];
            const int sx = cx << shf, sy = cy << shf;
            int bw = x1 - sx; if (bw > k) bw = k;      /* 右缘裁剪 */
            int bh = y1 - sy; if (bh > k) bh = k;      /* 下缘裁剪 */
            /* v43 根因修复: v37 起 dst 把像素索引当字节偏移 (漏 *4) —
               每个 4B 字变成 4 个连续缓存像素的 R 通道 → 左 1/4 宽灰条 (用户「压缩+黑白」);
               内容止于 x=2560/4=640、影子字 X 字节非 0、缓存有色而影子灰 — 全部对上了 */
            unsigned *d = (unsigned *)(dst + (size_t)sy * we_line + (size_t)sx * 4);
            const size_t stride = (size_t)(we_line >> 2);
            for (int j = 0; j < bh; j++) {
                unsigned *row = d + (size_t)j * stride;
                for (int i = 0; i < bw; i++) row[i] = we_to_native(p);
            }
        }
    }
    {   /* v43: 首 blit 后影子/缓存对拍 — 抓 blit 真实变换 */
        static int probed = 0;
        if (!probed) {
            probed = 1;
            /* v48.10: 探针行号/字节偏移钳位 — 小屏或高 SCALE 下防越界 */
            const size_t WL = (size_t)we_line, W3 = (size_t)cw * 3;
            const size_t o450 = WL > 1804 ? 1800 : WL - 4, o1800 = WL > 7204 ? 7200 : WL - 4,
                         o640 = WL > 2564 ? 2560 : WL - 4, o100 = WL > 404 ? 400 : WL - 4;
            const size_t q450 = W3 > 1353 ? 1350 : W3 - 3, q1800 = W3 > 5403 ? 5400 : W3 - 3,
                         q640 = W3 > 1923 ? 1920 : W3 - 3;
            const size_t pdr = we_yres > 1800 ? 1800 : (size_t)we_yres - 1;
            const size_t psr = wall_ch > 1800 ? 1800 : (size_t)wall_ch - 1;
            const unsigned char *r0 = wall_frame + psr * cw * 3;
            const unsigned char *sh0 = dst + pdr * we_line;
            char hexb[96];
            for (int i = 0; i < 32; i++) {
                static const char HX[] = "0123456789abcdef";
                unsigned char v = sh0[1792 + i];
                hexb[i * 2] = HX[v >> 4]; hexb[i * 2 + 1] = HX[v & 15];
            }
            syslog(LOG_INFO, "[wall] blitprobe line=%u sh450=%08x sh1800=%08x sh640=%08x sh0_100=%08x | bytes1792=%s | ca450=%02x%02x%02x ca1800=%02x%02x%02x ca640=%02x%02x%02x",
                   we_line,
                   *(const unsigned *)(sh0 + o450), *(const unsigned *)(sh0 + o1800),
                   *(const unsigned *)(sh0 + o640), *(const unsigned *)(sh0 + o100),
                   hexb,
                   r0[q450], r0[q450 + 1], r0[q450 + 2],
                   r0[q1800], r0[q1800 + 1], r0[q1800 + 2],
                   r0[q640], r0[q640 + 1], r0[q640 + 2]);
        }
    }
}

/* ---------------- v44: 主流三后端 ---------------- */
/* stream — 照搬 Android 视频壁纸: 解码器常开、帧流式上屏、不缓存整段 (-stream_loop 循环)。
   本机前提已实测: vaapi + -threads 1 无竞态 (VAVG 132.8 ×8 恒有色)。 */
static int wall_stream_open(void) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        close(pfd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 2); close(dn); }
        char vf[160];
        unsigned sw = (wall_ch * 16) / 9;
        if (wall_backend == 4) {
            /* v44.1 intra: 资产已预烘 hflip/scale/crop/bt709, 运行期只解码+转 rgb24 */
            snprintf(vf, sizeof vf, "format=rgb24");
        } else if (sw > wall_cw)
            snprintf(vf, sizeof vf, "hflip,scale=%u:%u:flags=lanczos:in_color_matrix=bt709,crop=%u:%u:%u:0,format=rgb24",
                     sw, wall_ch, wall_cw, wall_ch, (sw - wall_cw) / 2);
        else
            snprintf(vf, sizeof vf, "hflip,scale=%u:%u:flags=lanczos:in_color_matrix=bt709,format=rgb24", wall_cw, wall_ch);
        execl(WALL_FFMPEG, "ffmpeg",
              "-nostdin", "-loglevel", "error", "-threads", "1", "-hwaccel", "vaapi",
              "-re", "-stream_loop", "-1", "-i", wall_path, "-vf", vf, "-f", "rawvideo", "-",
              (char *)NULL);   /* -re: 按源帧率上送, 等价 Android Surface 的 vsync 自然节奏 */
        _exit(127);
    }
    close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    syslog(LOG_INFO, "[wall] stream 后端: ffmpeg 硬解常开 (-stream_loop -1), 不缓存整段");
    return pfd[0];
}

/* 流式消费: 非阻塞累积满一帧即替换呈现帧 (只留 1 帧, RAM≈0) */
static void wall_consume(void) {
    for (;;) {
        ssize_t r = read(wall_pipe, wall_sbuf + wall_part, wall_fsize - wall_part);
        if (r > 0) {
            wall_part += (size_t)r;
            if (wall_part == wall_fsize) {
                wall_part = 0;
                wall_frame = wall_sbuf;
                g_wall_ready = 1;
                we_seq++;
                continue;
            }
            continue;
        }
        if (r == 0) {                          /* v48.10: ffmpeg 死 — 管道 EOF 恒可读, 宿主 select 会空转 */
            syslog(LOG_ERR, "[wall] stream: ffmpeg pipe EOF (解码进程死?), stream 后端停用");
            close(wall_pipe);
            wall_pipe = -1;
        }
        break;   /* EAGAIN */
    }
}

/* seq — 照搬帧动画类 App: 全部帧预解成 WebP 压缩态存 RAM (~几十MB), 用时解压上屏 */
static unsigned wall_seq_fill(void) {
    int pfd[2];
    if (pipe(pfd) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return 0; }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        close(pfd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 2); close(dn); }
        char vf[160];
        unsigned sw = (wall_ch * 16) / 9;
        if (sw > wall_cw)
            snprintf(vf, sizeof vf, "hflip,scale=%u:%u:flags=lanczos:in_color_matrix=bt709,crop=%u:%u:%u:0,format=rgb24",
                     sw, wall_ch, wall_cw, wall_ch, (sw - wall_cw) / 2);
        else
            snprintf(vf, sizeof vf, "hflip,scale=%u:%u:flags=lanczos:in_color_matrix=bt709,format=rgb24", wall_cw, wall_ch);
        execl(WALL_FFMPEG, "ffmpeg",
              "-nostdin", "-loglevel", "error", "-threads", "1",
              "-i", wall_path, "-vf", vf, "-f", "rawvideo", "-",
              (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    unsigned n = 0;
    for (;;) {
        ssize_t got = 0;
        while (got < (ssize_t)wall_fsize) {
            ssize_t r = read(pfd[0], wall_sbuf + got, wall_fsize - (size_t)got);
            if (r <= 0) break;
            got += r;
        }
        if (got < (ssize_t)wall_fsize) break;
        uint8_t *out = NULL;
        size_t osz = WebPEncodeRGB(wall_sbuf, (int)wall_cw, (int)wall_ch, (int)wall_cw * 3, 90.f, &out);
        if (osz && out) {
            seq_buf = realloc(seq_buf, (size_t)(n + 1) * sizeof *seq_buf);
            seq_len = realloc(seq_len, (size_t)(n + 1) * sizeof *seq_len);
            seq_buf[n] = out;
            seq_len[n] = (size_t)osz;
            n++;
        } else if (out) WebPFree(out);
    }
    close(pfd[0]);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return n;
}

static void wall_seq_decode(unsigned idx) {
    if (idx >= seq_n) return;
    int w = 0, h = 0;
    uint8_t *rgb = WebPDecodeRGB(seq_buf[idx], seq_len[idx], &w, &h);
    if (!rgb) return;
    if ((unsigned)w == wall_cw && (unsigned)h == wall_ch && wall_sbuf)
        memcpy(wall_sbuf, rgb, wall_fsize);
    WebPFree(rgb);
    wall_frame = wall_sbuf;
    g_wall_ready = 1;
}

/* proc — 照搬星空类 App: 零资产, 每帧程序化画 (梯度夜空 + 三层视差星场 + 闪烁)。dst = 宿主影子 */
static void wall_proc_render(unsigned char *dst) {
    static float sx[512], sy[512], sz[512], sp[512];
    static int init = 0;
    if (!init) {
        init = 1;
        unsigned seed = 20261229u;
        for (int i = 0; i < 512; i++) {
            seed = seed * 1103515245u + 12345u; sx[i] = (float)((seed >> 8) % 2560);
            seed = seed * 1103515245u + 12345u; sy[i] = (float)((seed >> 8) % (unsigned)(we_yres ? we_yres : 1));   /* v48.10: 星场钳到屏高 */
            sz[i] = 0.3f + (float)((seed >> 16) & 255) / 255.f;          /* 深度 → 速度/亮度/大小 */
            sp[i] = 4.f + sz[i] * 26.f;
        }
    }
    long long t = we_now_ms();
    for (unsigned yy = 0; yy < (unsigned)we_yres; yy++) {
        unsigned char *prow = dst + (size_t)yy * we_line;
        const int g = (int)(yy * 22 / we_yres);          /* 顶深蓝 → 底暗紫灰 */
        for (unsigned xx = 0; xx < (unsigned)we_xres; xx++) {
            *(unsigned *)(prow + (size_t)xx * 4) =
                we_to_native(((10 + g / 3) << 16) | ((14 + g / 2) << 8) | (26 + g));
        }
    }
    for (int i = 0; i < 512; i++) {
        /* t 取模防开机大数溢出屏幕 (v44: 曾致全部星点 px 出界被 continue 吃掉) */
        float x = sx[i] + (float)(t % 600000) / 1000.f * sp[i] * sz[i];
        if (x >= 2560.f) x -= 2560.f * (float)((int)(x / 2560.f));
        if (x >= 2560.f) x -= 2560.f;
        int px = (int)x, py = (int)sy[i];
        const int tw = (int)(110 + 140 * sz[i] * (0.6f + 0.4f * (float)((t / 260 + i * 37) % 40) / 40.f));
        const int b = tw < 255 ? tw : 255;
        for (int j = 0; j < (int)sz[i] * 2 + 1; j++) {
            const int xx = px + j;
            if (xx < 0 || xx >= we_xres) continue;
            unsigned char *p = dst + (size_t)py * we_line + (size_t)xx * 4;
            unsigned w = *(const unsigned *)p;
            int r = ((w >> 16) & 255) + b, gg = ((w >> 8) & 255) + b, bb = (w & 255) + b;
            if (r > 255) r = 255;
            if (gg > 255) gg = 255;
            if (bb > 255) bb = 255;
            *(unsigned *)p = we_to_native((r << 16) | (gg << 8) | bb);
        }
    }
}

/* ---------------- v46: gpu 后端实现 ---------------- */
/* 设置平面对象属性: 按名字找属性, 枚举名匹配(精确或子串, 容内核命名差异), 无枚举则回退整数 */
static void gpu_plane_prop(uint32_t plane, const char *prop, const char *want, uint64_t fallback) {
    drmModeObjectProperties *op = drmModeObjectGetProperties(we_kms_fd, plane, DRM_MODE_OBJECT_PLANE);
    if (!op) return;
    int pidx = -1;
    drmModePropertyPtr pp = NULL;
    for (uint32_t i = 0; i < op->count_props; i++) {
        drmModePropertyPtr q = drmModeGetProperty(we_kms_fd, op->props[i]);
        if (!q) continue;
        if (!strcmp(q->name, prop)) { pidx = (int)i; pp = q; break; }
        drmModeFreeProperty(q);
    }
    if (pidx < 0) {
        syslog(LOG_WARNING, "[wall] gpu: plane %u 无属性 %s", plane, prop);
        drmModeFreeObjectProperties(op);
        return;
    }
    uint64_t val = fallback; int matched = 0;
    for (int k = 0; k < pp->count_enums; k++) {
        const char *en = pp->enums[k].name;
        if (!en[0]) continue;
        if (!strcasecmp(en, want) || strstr(en, want)) { val = pp->enums[k].value; matched = 1; break; }
    }
    /* 新内核 uapi 只有单属性设置接口 (drm_mode_obj_set_property, ioctl 0xBA);
       批量 drmModeObjectSetProperties 已从头部移除 */
    struct drm_mode_obj_set_property sp;
    memset(&sp, 0, sizeof sp);
    sp.value = val;
    sp.prop_id = op->props[pidx];
    sp.obj_id = plane;
    sp.obj_type = DRM_MODE_OBJECT_PLANE;
    if (drmIoctl(we_kms_fd, DRM_IOCTL_MODE_OBJ_SETPROPERTY, &sp) < 0)
        syslog(LOG_ERR, "[wall] gpu set %s=%llu 失败: %s", prop, (unsigned long long)val, strerror(errno));
    else
        syslog(LOG_INFO, "[wall] gpu plane %u %s=%llu%s", plane, prop,
               (unsigned long long)val, matched ? "" : " (回退整数)");
    drmModeFreeProperty(pp);
    drmModeFreeObjectProperties(op);
}

#define GPU_MAXSURF 64
static struct { int used; int sid; uint32_t fb; } gpu_surf[GPU_MAXSURF];

/* 解码面 → FB: DRM_PRIME_2 导出 + plain addFB2 (变体 B, 实测 addFB2WithModifiers
   对本机 Mesa 导出 BO 恒 EINVAL; plain addFB2 由驱动读 BO 自身 tiling flags) */
static uint32_t gpu_surf_to_fb(int sid) {
    for (int i = 0; i < GPU_MAXSURF; i++)
        if (gpu_surf[i].used && gpu_surf[i].sid == sid) return gpu_surf[i].fb;
    VADRMPRIMESurfaceDescriptor d;
    memset(&d, 0, sizeof d);
    VAStatus st = vaExportSurfaceHandle(gpu_dpy, (VASurfaceID)sid,
                                        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                        &d);
    if (st != VA_STATUS_SUCCESS || d.num_objects < 1 || d.num_layers < 1) {
        syslog(LOG_ERR, "[wall] gpu export sid=%d -> %d(%s)", sid, (int)st, vaErrorStr(st));
        return 0;
    }
    uint32_t handle = 0;
    if (drmPrimeFDToHandle(we_kms_fd, d.objects[0].fd, &handle) < 0) {
        syslog(LOG_ERR, "[wall] gpu prime: %s", strerror(errno));
        for (uint32_t oi = 0; oi < d.num_objects; oi++) close(d.objects[oi].fd);
        return 0;
    }
    for (uint32_t oi = 0; oi < d.num_objects; oi++) close(d.objects[oi].fd);
    uint32_t npl = d.layers[0].num_planes < 4 ? d.layers[0].num_planes : 4;
    uint32_t lfmt = d.layers[0].drm_format;
    if (lfmt != DRM_FORMAT_NV12 && lfmt != DRM_FORMAT_P010) {
        syslog(LOG_ERR, "[wall] gpu 不支持的层格式 %#x", lfmt);
        struct drm_gem_close gc; memset(&gc, 0, sizeof gc); gc.handle = handle;
        drmIoctl(we_kms_fd, DRM_IOCTL_GEM_CLOSE, &gc);
        return 0;
    }
    uint32_t hd[4] = {0}, pi[4] = {0}, of[4] = {0};
    for (uint32_t i = 0; i < npl; i++) {
        hd[i] = handle;                        /* object_index 全 0 (单 BO) */
        pi[i] = d.layers[0].pitch[i];         /* descriptor 几何 (变体 B 实测值) */
        of[i] = d.layers[0].offset[i];
    }
    uint32_t fb = 0;
    if (drmModeAddFB2(we_kms_fd, d.width, d.height, lfmt, hd, pi, of, &fb, 0) < 0) {
        syslog(LOG_ERR, "[wall] gpu addFB2 %ux%u fmt=%#x pitch=%u off=%u/%u: %s",
               d.width, d.height, lfmt, pi[0], of[0], of[1], strerror(errno));
        struct drm_gem_close gc; memset(&gc, 0, sizeof gc); gc.handle = handle;
        drmIoctl(we_kms_fd, DRM_IOCTL_GEM_CLOSE, &gc);
        return 0;
    }
    for (int i = 0; i < GPU_MAXSURF; i++) if (!gpu_surf[i].used) {
        gpu_surf[i].used = 1; gpu_surf[i].sid = sid; gpu_surf[i].fb = fb; break;
    }
    return fb;
}

static enum AVPixelFormat gpu_get_format(AVCodecContext *ctx, const enum AVPixelFormat *fmt) {
    (void)ctx;
    for (; *fmt != AV_PIX_FMT_NONE; fmt++)
        if (*fmt == AV_PIX_FMT_VAAPI) return AV_PIX_FMT_VAAPI;
    return AV_PIX_FMT_NONE;
}

/* 一帧上屏 + wall_fps 绝对时间节奏; 落后 >1s (熄屏/暂停恢复) 对齐齐平防追赶突发 */
static void gpu_present(AVFrame *frm) {
    int sid = (int)(intptr_t)frm->data[3];
    uint32_t fb = gpu_surf_to_fb(sid);
    if (fb) {
        if (drmModeSetPlane(we_kms_fd, gpu_video_plane, we_kms_crtc, fb, 0, 0, 0,
                            we_xres, we_yres, 0, 0,
                            (uint32_t)frm->width << 16, (uint32_t)frm->height << 16) < 0) {
            static int logged = 0;
            if (!logged) { syslog(LOG_ERR, "[wall] gpu setplane: %s", strerror(errno)); logged = 1; }
        }
    }
    av_frame_unref(frm);
    static struct timespec next; static int have = 0;
    const long period = 1000000000L / (wall_fps > 0 ? wall_fps : 24);
    struct timespec tn; clock_gettime(CLOCK_MONOTONIC, &tn);
    if (!have) { next = tn; have = 1; }
    else {
        long long now = (long long)tn.tv_sec * 1000000000LL + tn.tv_nsec;
        long long nxt = (long long)next.tv_sec * 1000000000LL + next.tv_nsec;
        if (now - nxt > 1000000000LL) next = tn;      /* 对齐齐平 */
        else {
            next.tv_nsec += period;
            while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        }
    }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
}

static void gpu_submit(AVCodecContext *ctx, AVPacket *pkt, AVFrame *frm) {
    int ret = avcodec_send_packet(ctx, pkt);
    if (ret == AVERROR(EAGAIN)) {
        while (avcodec_receive_frame(ctx, frm) == 0) gpu_present(frm);
        ret = avcodec_send_packet(ctx, pkt);
    }
    if (ret < 0 && ret != AVERROR(EINVAL)) {
        static int logged = 0;
        if (!logged) { char e[128]; av_strerror(ret, e, sizeof e); syslog(LOG_ERR, "[wall] gpu send: %s", e); logged = 1; }
    }
    while (avcodec_receive_frame(ctx, frm) == 0) gpu_present(frm);
}

/* 解码线程: 文件→parser→VAAPI 解码→导出→上屏, wall_fps 节奏, EOF 回绕
   (接缝 = flush_buffers + parser 重建 + fseek; NULL 排空法实测令 VAAPI 拒收新包)。
   wall_on=0 (设置菜单关) 或熄屏 → 暂停 (50ms 轮询), 恢复即续。
   v46.1: wall_on 1→0 跳变时禁用视频平面 (setplane fb=0) — 关壁纸后缝隙不再留冻帧;
   恢复由下一帧 gpu_present 自动重新使能 (present 无去重)。熄屏暂停不禁平面 (唤醒即续无黑窗)。 */
static void *gpu_thread(void *ud) {
    (void)ud;
    static unsigned char inbuf[1 << 20];    /* v47: 4MB→1MB (HEVC NAL 均 <100KB, 1MB 足够) */
    AVBufferRef *hwref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VAAPI);
    if (!hwref) { syslog(LOG_ERR, "[wall] gpu: hwdevice alloc 失败"); gpu_run = 0; return NULL; }
    AVHWDeviceContext *hw = (AVHWDeviceContext *)hwref->data;   /* data 在本 ffmpeg 是 uint8_t* */
    ((AVVAAPIDeviceContext *)hw->hwctx)->display = gpu_dpy;
    int rr = av_hwdevice_ctx_init(hwref);
    if (rr < 0) {
        char e[128]; av_strerror(rr, e, sizeof e);
        syslog(LOG_ERR, "[wall] gpu: hwdevice init: %s", e);
        av_buffer_unref(&hwref); gpu_run = 0; return NULL;
    }
    const AVCodec *dec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    AVCodecContext *ctx = dec ? avcodec_alloc_context3(dec) : NULL;
    if (!ctx) { syslog(LOG_ERR, "[wall] gpu: 无 HEVC 解码器"); av_buffer_unref(&hwref); gpu_run = 0; return NULL; }
    ctx->hw_device_ctx = av_buffer_ref(hwref);
    ctx->get_format = gpu_get_format;
    ctx->extra_hw_frames = 12;              /* 12 面池 ≈47MB, 驻 VRAM 分区空位 */
    rr = avcodec_open2(ctx, dec, NULL);
    if (rr < 0) {
        char e[128]; av_strerror(rr, e, sizeof e);
        syslog(LOG_ERR, "[wall] gpu: codec open: %s", e);
        avcodec_free_context(&ctx); av_buffer_unref(&hwref); gpu_run = 0; return NULL;
    }
    FILE *f = fopen(wall_path, "rb");
    if (!f) {
        syslog(LOG_ERR, "[wall] gpu: 打不开 %s: %s", wall_path, strerror(errno));
        avcodec_free_context(&ctx); av_buffer_unref(&hwref); gpu_run = 0; return NULL;
    }
    AVCodecParserContext *ps = av_parser_init(AV_CODEC_ID_HEVC);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frm = av_frame_alloc();
    syslog(LOG_INFO, "[wall] gpu 解码线程启动: %s", wall_path);
    static int was_off = 0;
    while (gpu_run) {
        int woff = !wall_on;
        if (woff != was_off) {                            /* v46.1: 关壁纸跳变 → 禁用视频平面 (缝隙回黑, 不留冻帧) */
            was_off = woff;
            if (woff && gpu_video_plane && we_kms_fd >= 0)
                drmModeSetPlane(we_kms_fd, gpu_video_plane, we_kms_crtc, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        }
        if (!wall_on || we_screen_off) { usleep(50000); continue; }
        size_t got = fread(inbuf, 1, sizeof inbuf, f);
        if (got == 0) {
            int u;
            while ((u = av_parser_parse2(ps, ctx, &pkt->data, &pkt->size, NULL, 0, 0, 0, 0)) > 0) {
                if (pkt->size > 0) { gpu_submit(ctx, pkt, frm); av_packet_unref(pkt); }
            }
            avcodec_flush_buffers(ctx);
            av_parser_close(ps);
            ps = av_parser_init(AV_CODEC_ID_HEVC);
            fseek(f, 0, SEEK_SET);
            continue;
        }
        size_t off = 0;
        while (off < got) {
            int used = av_parser_parse2(ps, ctx, &pkt->data, &pkt->size,
                                        inbuf + off, (int)(got - off), 0, 0, 0);
            if (used <= 0) break;
            off += used;
            if (pkt->size > 0) { gpu_submit(ctx, pkt, frm); av_packet_unref(pkt); }
        }
    }
    fclose(f);
    av_parser_close(ps);
    av_packet_free(&pkt);
    av_frame_free(&frm);
    avcodec_free_context(&ctx);
    av_buffer_unref(&hwref);
    syslog(LOG_INFO, "[wall] gpu 解码线程退出");
    return NULL;
}

static void gpu_teardown(void) {
    if (gpu_run) { gpu_run = 0; pthread_join(gpu_thr, NULL); }
    if (gpu_dpy) { vaTerminate(gpu_dpy); gpu_dpy = NULL; }
    if (we_kms_fd >= 0) {
        if (gpu_video_plane) drmModeSetPlane(we_kms_fd, gpu_video_plane, we_kms_crtc, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        if (gpu_ui_plane) drmModeSetPlane(we_kms_fd, gpu_ui_plane, we_kms_crtc, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        for (int i = 0; i < 2; i++) {
            if (gpu_ui_fb[i]) drmModeRmFB(we_kms_fd, gpu_ui_fb[i]);
            if (gpu_ui_hnd[i]) {
                struct drm_gem_close gc; memset(&gc, 0, sizeof gc); gc.handle = gpu_ui_hnd[i];
                drmIoctl(we_kms_fd, DRM_IOCTL_GEM_CLOSE, &gc);
            }
            if (gpu_ui_map[i] && gpu_ui_map[i] != MAP_FAILED) munmap(gpu_ui_map[i], gpu_ui_sz);
        }
    }
    gpu_ui_map[0] = gpu_ui_map[1] = MAP_FAILED;
    gpu_ui_fb[0] = gpu_ui_fb[1] = 0; gpu_ui_hnd[0] = gpu_ui_hnd[1] = 0; gpu_ui_sz = 0;
    gpu_ui_cur = 0;
    gpu_video_plane = 0; gpu_ui_plane = 0;
    for (int i = 0; i < GPU_MAXSURF; i++) {
        if (gpu_surf[i].used && gpu_surf[i].fb) drmModeRmFB(we_kms_fd, gpu_surf[i].fb);   /* v48.10: 回收缓存 per-surface FB */
        gpu_surf[i].used = 0;
    }
    gpu_on = 0;
}

/* 挂载 gpu 后端: UI BO (ARGB8888 初始全透明) + 选平面 + 视频平面编码/范围 + UI 混合模式
   + VA display + UI 平面使能。0=成功; 失败宿主回退现后端 (gpu_on 保持 0)。 */
int wall_engine_kms_attach(int fd_, int crtc_, int x, int y, int line_) {
    we_kms_fd = fd_; we_kms_crtc = crtc_;
    we_xres = x; we_yres = y; we_line = line_;
    /* UI BO ×2 (双缓冲, ARGB8888 初始全透明): 绘入背板、setplane 原子切换, 消渐进绘制闪烁 */
    struct drm_mode_create_dumb cr; memset(&cr, 0, sizeof cr);
    cr.width = we_xres; cr.height = we_yres; cr.bpp = 32;
    for (int i = 0; i < 2; i++) {
        if (drmIoctl(we_kms_fd, DRM_IOCTL_MODE_CREATE_DUMB, &cr) < 0) { perror("wall: gpu create_dumb"); return -1; }
        gpu_ui_hnd[i] = cr.handle; gpu_ui_sz = cr.size;
        struct drm_mode_map_dumb md; memset(&md, 0, sizeof md); md.handle = cr.handle;
        if (drmIoctl(we_kms_fd, DRM_IOCTL_MODE_MAP_DUMB, &md) < 0) goto err;
        gpu_ui_map[i] = mmap(NULL, cr.size, PROT_READ | PROT_WRITE, MAP_SHARED, we_kms_fd, md.offset);
        if (gpu_ui_map[i] == MAP_FAILED) { perror("wall: gpu mmap ui bo"); goto err; }
        memset(gpu_ui_map[i], 0, cr.size);
        uint32_t hd4[4] = { cr.handle, 0, 0, 0 }, pi4[4] = { cr.pitch, 0, 0, 0 }, of4[4] = { 0, 0, 0, 0 };
        if (drmModeAddFB2(we_kms_fd, we_xres, we_yres, DRM_FORMAT_ARGB8888, hd4, pi4, of4, &gpu_ui_fb[i], 0) < 0) {
            perror("wall: gpu ui addFB2"); goto err;
        }
    }
    /* 选平面: 视频 = 可路由+空闲+NV12|P010; UI = 可路由+空闲+ARGB8888 (与视频不同) */
    drmSetClientCap(we_kms_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    drmModeRes *res = drmModeGetResources(we_kms_fd);
    int cidx = -1;
    if (res) for (int i = 0; i < res->count_crtcs; i++) if (res->crtcs[i] == (uint32_t)we_kms_crtc) { cidx = i; break; }
    drmModePlaneRes *plres = (res && cidx >= 0) ? drmModeGetPlaneResources(we_kms_fd) : NULL;
    uint32_t vp = 0, up = 0;
    if (plres) {
        for (uint32_t i = 0; i < plres->count_planes; i++) {
            drmModePlane *p = drmModeGetPlane(we_kms_fd, plres->planes[i]);
            if (!p) continue;
            int yuv = 0, argb = 0;
            for (uint32_t j = 0; j < p->count_formats; j++) {
                if (p->formats[j] == DRM_FORMAT_NV12 || p->formats[j] == DRM_FORMAT_P010) yuv = 1;
                if (p->formats[j] == DRM_FORMAT_ARGB8888) argb = 1;
            }
            int ok = !p->fb_id && (p->possible_crtcs & (1u << cidx));
            if (ok && yuv && !vp) vp = p->plane_id;
            else if (ok && argb && !up && p->plane_id != vp) up = p->plane_id;
            drmModeFreePlane(p);
        }
    }
    if (res) drmModeFreeResources(res);
    if (plres) drmModeFreePlaneResources(plres);
    if (!vp || !up) {
        syslog(LOG_ERR, "[wall] gpu: 无可用平面 (video=%u ui=%u cidx=%d)", vp, up, cidx);
        goto err;
    }
    gpu_video_plane = vp; gpu_ui_plane = up;
    /* 属性: 视频平面编码/范围 (修亮度色偏); UI 平面混合模式 */
    gpu_plane_prop(vp, "COLOR_ENCODING", "709", 1);
    gpu_plane_prop(vp, "COLOR_RANGE", "limited", 2);
    gpu_plane_prop(up, "pixel blend mode", "premultiplied", 0);
    /* VA display: 与解码线程共用 (master fd 上) */
    gpu_dpy = vaGetDisplayDRM(we_kms_fd);
    if (!gpu_dpy) { syslog(LOG_ERR, "[wall] gpu vaGetDisplayDRM 失败"); goto err; }
    int vmaj = 0, vmin = 0;
    if (vaInitialize(gpu_dpy, &vmaj, &vmin) != VA_STATUS_SUCCESS) {
        syslog(LOG_ERR, "[wall] gpu vaInitialize 失败"); gpu_dpy = NULL; goto err;
    }
    if (drmModeSetPlane(we_kms_fd, gpu_ui_plane, we_kms_crtc, gpu_ui_fb[0], 0, 0, 0,
                        we_xres, we_yres, 0, 0,
                        (uint32_t)we_xres << 16, (uint32_t)we_yres << 16) < 0) {
        perror("wall: gpu ui setplane"); goto err;
    }
    syslog(LOG_INFO, "[wall] gpu 后端就绪: VA %d.%d 视频平面=%u UI平面=%u (解码面驻 VRAM)",
           vmaj, vmin, vp, up);
    gpu_on = 1;
    return 0;
err:
    gpu_teardown();
    return -1;
}

/* 统一启动入口 (启动与设置菜单共用); 1=正在播放 */
int wall_engine_start(void) {
    if (wall_backend == 5) {                            /* v46: gpu 后端 — 解码线程 */
        if (!gpu_on) { syslog(LOG_ERR, "[wall] gpu 后端不可用 (KMS/gpu 初始化失败)"); return 0; }
        if (!gpu_run) {
            gpu_run = 1;
            if (pthread_create(&gpu_thr, NULL, gpu_thread, NULL) != 0) {
                gpu_run = 0; syslog(LOG_ERR, "[wall] gpu 线程创建失败"); return 0;
            }
        }
        wall_on = 1; g_wall_ready = 1; wall_ncache = 0;
        we_seq++;                                       /* 立即重绘: UI 转透明露出视频 */
        syslog(LOG_INFO, "[wall] gpu 后端启动: 进程内解码 → 视频平面 %u (解码面驻 VRAM)", gpu_video_plane);
        return 1;
    }
    if (wall_backend == 1 || wall_backend == 4) {
        if (!wall_sbuf) wall_sbuf = malloc(wall_fsize);
        if (wall_sbuf && wall_pipe < 0) wall_pipe = wall_stream_open();
        if (wall_pipe >= 0) { wall_on = 1; wall_t0 = 0; wall_idx = 0; g_wall_ready = 0; return 1; }
        syslog(LOG_ERR, "[wall] stream 启动失败");
        return 0;
    }
    if (wall_backend == 2) {
        if (!wall_sbuf) wall_sbuf = malloc(wall_fsize);
        if (seq_n == 0 && wall_sbuf) seq_n = wall_seq_fill();
        if (seq_n) {
            wall_on = 1; wall_t0 = 0; wall_idx = 0; g_wall_ready = 0;
            wall_ncache = seq_n;                    /* 帧索引循环按 wall_ncache 走 */
            syslog(LOG_INFO, "[wall] seq 后端: %u 帧 WebP 压缩存 RAM (用时解压)", seq_n);
            return 1;
        }
        syslog(LOG_ERR, "[wall] seq 填充失败");
        return 0;
    }
    if (wall_backend == 3) {
        wall_on = 1; wall_t0 = 0; wall_idx = 0; g_wall_ready = 1; wall_ncache = 1;
        syslog(LOG_INFO, "[wall] proc 后端: 程序化星空, 零资产");
        return 1;
    }
    if (wall_ncache == 0) wall_ncache = wall_fill();
    if (wall_ncache) {
        wall_on = 1; wall_t0 = 0; wall_idx = 0;
        syslog(LOG_INFO, "[wall] 壁纸缓存就绪: %u 帧 @%dfps", wall_ncache, wall_fps);
        return 1;
    }
    syslog(LOG_ERR, "[wall] 壁纸缓存填充失败 (ffmpeg/素材)");
    return 0;
}

/* 设置菜单开关语义 (v32 第一个真实设置动作): 关=停播放缓存保留; 开=统一启动入口 */
int wall_engine_set_on(int on) {
    if (on) {
        if (wall_enabled != 1) {
            syslog(LOG_INFO, "[wall] 壁纸不可用 (VLOOP_WALLPAPER/ffmpeg/素材 缺失)");
            return 0;
        }
        return wall_engine_start();
    }
    if (!wall_on) return 1;
    wall_on = 0; g_wall_ready = 0; wall_t0 = 0;      /* 停播放; 缓存保留 (重开不重解码) */
    if (gpu_on) syslog(LOG_INFO, "[wall] 壁纸关 (gpu: 解码暂停、视频平面禁用)");
    else syslog(LOG_INFO, "[wall] 壁纸关 (缓存保留 %u 帧)", wall_ncache);
    return 1;
}

/* 主循环每帧调: 时间驱动帧索引 (cache/seq) + proc 心跳; 换帧 → we_seq++ */
void wall_engine_tick(void) {
    static long long proc_tick = 0;              /* v44: proc 后端帧率心跳 (无缓存索引驱动) */
    if (wall_on && wall_ncache && wall_backend != 3 && wall_backend != 1 && wall_backend != 4) {   /* v33: 时间驱动帧索引; stream/intra 由管道驱动不走这 */
        long nowm = we_now_ms();
        if (!wall_t0) wall_t0 = nowm;
        unsigned tgt = (unsigned)(((nowm - wall_t0) * (long)wall_fps) / 1000) % wall_ncache;
        if (tgt != wall_idx) {
            wall_idx = tgt;
            if (wall_backend == 2) wall_seq_decode(tgt);       /* v44: 用时解压 */
            else if (wall_backend != 1)
                wall_frame = wall_cache + (size_t)wall_idx * wall_fsize;
            g_wall_ready = 1;
            we_seq++;
        }
    }
    if (wall_on && wall_backend == 3) {
        if (!proc_tick) proc_tick = we_now_ms();
        else if (we_now_ms() - proc_tick >= 1000 / wall_fps) { proc_tick = we_now_ms(); we_seq++; }
    }
}

/* 基层铺底 (宿主 render_all 每帧调, 仅 gpu 平面未代劳时): 写进宿主影子 dst */
void wall_engine_draw_base(unsigned char *dst) {
    if (wall_backend == 3) wall_proc_render(dst);
    else wall_blit_rect(0, 0, we_xres, we_yres, dst);
    g_wall_renders++;
}

/* UI 影子 → UI 平面 (gpu 模式硬件 α-混; 宿主 render_all 每帧调) */
void wall_engine_ui_present(const unsigned char *src, size_t nbytes) {
    if (!gpu_on || gpu_ui_map[0] == MAP_FAILED) return;
    /* v48.30 双缓冲: 宿主绘入背板 (1-cur), present 时 setplane 原子切换。
       src==背板时跳过自拷贝; src 为外部缓冲时拷进背板。 */
    int back = 1 - gpu_ui_cur;
    if (src != (const unsigned char *)gpu_ui_map[back]) memcpy(gpu_ui_map[back], src, nbytes);
    int rc = drmModeSetPlane(we_kms_fd, gpu_ui_plane, we_kms_crtc, gpu_ui_fb[back], 0, 0, 0,
                    we_xres, we_yres, 0, 0,
                    (uint32_t)we_xres << 16, (uint32_t)we_yres << 16);
    /* v48.35: setplane 返回值此前不查 — 间歇失败会"影子活/屏冻"; 限频日志 + 30s 心跳 */
    static unsigned long np = 0, nf = 0;
    static time_t last_err = 0, last_hb = 0;
    np++;
    if (rc != 0) {
        nf++;
        if (time(NULL) - last_err > 5) {
            last_err = time(NULL);
            syslog(LOG_ERR, "[wall] setplane rc=%d (present#%lu fail#%lu)", rc, np, nf);
        }
    }
    time_t tnow = time(NULL);
    if (tnow - last_hb >= 30) {
        last_hb = tnow;
        syslog(LOG_INFO, "[wall] present hb: n=%lu fail=%lu cur=%d", np, nf, gpu_ui_cur);
    }
    gpu_ui_cur = back;
}

/* v48.29: UI 平面 BO 映射指针 — 宿主直接绘入, 省 16.4MB RAM 影子 + 每帧一次全帧 memcpy */
void *wall_engine_ui_target(void) {
    if (!gpu_on || gpu_ui_map[0] == MAP_FAILED) return NULL;
    return gpu_ui_map[1 - gpu_ui_cur];   /* v48.30: 背板 — 宿主绘入此处, present 时原子切换 */
}

/* v40 诊断: 缓存前 2 帧交宿主落盘 (隔离「仅首帧有色」vs「全缓存有色」); 返回写入字节数 */
size_t wall_engine_cache_dump(unsigned char *dst, size_t max) {
    if (!wall_cache || !wall_fsize) return 0;
    size_t n = (size_t)wall_fsize * 2;
    if (wall_ncache == 1) n = (size_t)wall_fsize;
    if (n > max) n = max;
    memcpy(dst, wall_cache, n);
    return n;
}

void wall_engine_release(void) { if (gpu_on) gpu_teardown(); }   /* 须在关 kms_fd 前 */
void wall_engine_screen_off(int off) { we_screen_off = off; }
void wall_engine_consume(void) { wall_consume(); }
int  wall_engine_is_on(void) { return wall_on; }
int  wall_engine_ready(void) { return g_wall_ready; }
int  wall_engine_active(void) { return wall_on && g_wall_ready; }
int  wall_engine_enabled(void) { return wall_enabled; }
int  wall_engine_gpu_on(void) { return gpu_on; }
int  wall_engine_panel_blend(void) { return g_panel_blend; }
int  wall_engine_only(void) { return g_wall_only; }
int  wall_engine_backend(void) { return wall_backend; }
int  wall_engine_pipe_fd(void) { return wall_pipe; }
unsigned wall_engine_frame_count(void) { return wall_ncache; }
unsigned long wall_engine_render_count(void) { return g_wall_renders; }
void wall_engine_render_reset(void) { g_wall_renders = 0; }
unsigned wall_engine_seq(void) { return we_seq; }