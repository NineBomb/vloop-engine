/*
 * wall_engine.h - 轻量 Linux 动态壁纸引擎 (v48 从 fbmon.c 拆出, 行为零变化)
 *
 * 引擎特点 (继承 fbmon v33-v47 实测结论):
 *   - 启动一次性解码进 RAM 帧缓存, 之后纯内存索引循环: 运行时无解码器/无管道/零停顿,
 *     帧率 = 时间驱动 (精确 fps, 不受 select 心跳量化);
 *   - 五后端: cache(全缓存) / stream(ffmpeg 管道硬解常开) / seq(WebP 序列压缩存 RAM) /
 *     proc(程序化星空, 零资产) / gpu(VAAPI 进程内解码 → KMS 视频平面, 解码面驻 VRAM 空位);
 *   - gpu 后端: 视频平面 + UI 平面硬件 α-混; 零 X/Wayland 依赖, 直接 KMS/DRM 扫描出;
 *   - 无字体依赖 (文字留给宿主); 依赖仅 libdrm / libav* / libva (+libwebp 给 seq)。
 *
 * 边界约定 (v48 同 repo 拆文件验证的 API):
 *   - 引擎不回调宿主: 宿主经 set_dims / kms_attach 提供几何与 KMS fd;
 *   - 重绘通知走帧序号轮询 (wall_engine_seq), 不注册回调;
 *   - 基层合成由宿主每帧调 draw_base (写进宿主影子缓冲) 或 ui_present (UI 平面);
 *   - 宿主轮询 is_on/active/gpu_on 决定自己的绘制分支 (panel_bg / render_all)。
 *
 * 像素约定: 与 fbmon 影子缓冲同 — u32, 通道位移 we_rs/we_gs/we_bs (set_dims 传入), α 恒 255。
 */
#ifndef WALL_ENGINE_H
#define WALL_ENGINE_H

/* 早期 env 解析 (VLOOP_WALLPAPER/_FILE/_SCALE/_BACKEND/_FPS/_PANEL_BLEND/_WALLONLY/_GPU);
   须在 KMS attach 之前调 (宿主 fb_takeover 开头)。幂等。 */
void wall_engine_init(void);
/* 宿主几何 (fb_takeover 取得 fb 参数后调): line = bytes/line, rs/gs/bs = 通道位移 */
void wall_engine_set_dims(int xres, int yres, int line, int rs, int gs, int bs);
/* KMS attach 之后定后端 (gpu_want→5 / 回退 0)、查素材、定 enabled; 返回 1=壁纸可用 */
int  wall_engine_finalize(void);
int  wall_engine_wants_gpu(void);
/* 挂载 gpu 后端: 建 UI BO + 选平面 + 平面属性 + VA display; 0=成功。失败宿主回退现后端 */
int  wall_engine_kms_attach(int kms_fd, int kms_crtc, int xres, int yres, int line);
void wall_engine_release(void);                  /* 停解码线程 + 拆双平面 (须在关 kms_fd 前) */
int  wall_engine_start(void);                    /* 按后端启动; 1=正在播放 */
int  wall_engine_set_on(int on);                 /* 设置菜单开关语义; 1=操作成功 */
int  wall_engine_is_on(void);
int  wall_engine_ready(void);
int  wall_engine_active(void);                   /* on && ready */
int  wall_engine_enabled(void);
int  wall_engine_gpu_on(void);                   /* 1=双平面呈现已生效 (视频平面代劳基层) */
int  wall_engine_panel_blend(void);
int  wall_engine_only(void);                     /* VLOOP_WALLONLY=1: 宿主监视全关 */
int  wall_engine_backend(void);
int  wall_engine_pipe_fd(void);                  /* stream 管道 fd; -1=无 */
void wall_engine_consume(void);                  /* 管道可读 → 换呈现帧 */
void wall_engine_tick(void);                     /* 时间驱动帧索引 / seq 解压 / proc 心跳 */
void wall_engine_draw_base(unsigned char *dst);  /* 基层铺底 (cache/seq blit 或 proc 星空) 写进 dst */
void wall_engine_ui_present(const unsigned char *src, size_t nbytes);  /* UI 影子 → UI 平面 setplane */
void *wall_engine_ui_target(void);                  /* v48.29: gpu 模式 UI 平面 BO 映射指针 (宿主直接绘入, 省影子缓冲) */
void wall_engine_screen_off(int off);            /* 熄屏: 解码暂停 (平面不禁, 唤醒即续) */
unsigned wall_engine_frame_count(void);          /* 缓存帧数 (诊断) */
unsigned long wall_engine_render_count(void);   /* 基层合成计数 (诊断) */
void wall_engine_render_reset(void);
unsigned wall_engine_seq(void);                  /* 帧/重绘序号: 宿主轮询置 dirty */
size_t wall_engine_cache_dump(unsigned char *dst, size_t max);  /* v40 诊断: 缓存前 2 帧交宿主落盘 */

#endif /* WALL_ENGINE_H */