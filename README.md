# vLoopEngine

VRAM 驻留循环播放引擎(VRAM-resident loop playback engine)。轻量 Linux 动态壁纸引擎:KMS/DRM 直扫描出,零 X/Wayland 依赖;启动一次性解码进 RAM,运行期零解码器、零管道、零停顿,纯内存索引循环。

> 展示名 **vLoopEngine**,仓库目录名 `vloop-engine`。对外(README / commit / 描述)统一用全名,避免被误读成某种内存加速技术。

## 初衷

AMD AI Max+ 395(Strix Halo)这类机器,系统层必须为显示输出划出约 512MB 专用 VRAM;而本地大模型部署时,统一内存几乎全被模型吃掉,这 512MB 在机器跑推理期间长期闲置。

vLoopEngine 把这块空闲的 VRAM 用起来:解码面池与 UI 合成面驻进这段 VRAM 空位(百兆量级),在服务器自己的屏幕上跑动态壁纸 + 监控面板——屏幕输出从此多一个不占模型显存的新选项,配合监控面板(宿主 paoai-monitor/fbmon)实现美化监控。

## 定向美化:幻X2025

在幻X2025(ROG Flow Z13 2025,对端)上,这套壁纸 + 监控构成「幻X 成为随身本地 AI 核心」的定向美化:屏幕本身即宣告一台随身 AI 核心正在推理。

## 引擎特点

- **VRAM 驻留**:gpu 后端 VAAPI 进程内解码,解码面驻 VRAM 空位;视频平面 + UI 平面硬件 α-混;零 X/Wayland 合成器依赖,直接 DRM/KMS 平面扫描出;熄屏走 DPMS,唤醒即续;
- **循环 = 内存索引**:启动一次性解码进 RAM 帧缓存,运行时无解码器 / 无管道 / 无队列,索引回绕零停顿;帧率时间驱动(精确 fps,不受 select 心跳量化);
- **五后端**:cache(全缓存)/ stream(ffmpeg 管道硬解常开)/ seq(WebP 序列压缩存 RAM)/ proc(程序化星空,零资产)/ gpu(VAAPI → KMS 视频平面,VRAM 驻留路径);
- **无字体依赖**:文字留给宿主;依赖仅 libdrm / libav* / libva(+ libwebp 给 seq)。

## 集成(宿主 API)

引擎不回调宿主;宿主经 ~25 个函数消费(见 `wall_engine.h`):`wall_engine_set_dims` 给几何、`wall_engine_kms_attach` 给 KMS fd、每帧 `wall_engine_draw_base` / `wall_engine_ui_present` 传影子缓冲、`wall_engine_tick` 驱动帧索引、宿主轮询 `wall_engine_seq()` 置 dirty。当前宿主:paoai-monitor/fbmon(以 submodule 引入本仓库)。

## 构建

```
make    # 产出 libvloopengine.a(wall_engine.o)
```

消费者接法:本仓库以 submodule 引入宿主仓库(或置于宿主同级目录),宿主 Makefile 以 `-I<vloop-engine 目录>` 把 `wall_engine.c` 与宿主源一起编译。