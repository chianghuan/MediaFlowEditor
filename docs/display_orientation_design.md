# 视频与静态图 DisplayMatrix / SAR 几何纠偏架构设计

本文档记录 MediaFlowEditor 对容器 `DisplayMatrix`、老式 `rotate` 元数据、像素宽高比（SAR）与静态图 EXIF 方向的统一规范与管线落点决策。

---

## 1. 影响素材最终展示宽高的属性与标准顺序

按 ISO/IEC 14496-12（MP4/ISOBMFF）、QuickTime 与 FFmpeg 规范，从编码存储帧到最终屏幕展示画幅，按严格顺序经历以下步骤：

1. **编码层裁剪（SPS Crop）**：H.264/HEVC 宏块对齐填充由解码器/容器参数自动裁去（`AVCodecParameters::width/height` 与 `AVFrame::width/height` 已是有效存储像素尺寸 $(W_0, H_0)$）。
2. **容器级有效画面裁剪（Clean Aperture / Frame Cropping）**：若存在 `clap` / `crop_*`，先裁得 $(W_1, H_1)$；普通素材均为 0，即 $W_1 = W_0, H_1 = H_0$。
3. **像素宽高比（SAR / PAR）还原为方形像素**：
   - 通过 `av_guess_sample_aspect_ratio(fmt_ctx, stream, frame)` 获取 $\text{SAR} = n / d$（无效或 `0/1` 视为 `1/1`）。
   - **朝不缩小原分辨率的方向换算**，避免丢清晰度：
     - 若 $n > d$（像素偏宽，如 HDV `1440×1080` + `4:3`）：$s_x = n/d, s_y = 1.0 \implies W_2 = \operatorname{round}(W_1 \cdot n / d),\; H_2 = H_1$。
     - 若 $n < d$（像素偏高，如 `3:4`）：$s_x = 1.0, s_y = d/n \implies W_2 = W_1,\; H_2 = \operatorname{round}(H_1 \cdot d / n)$。
   - **顺序约束**：SAR 必须作用在旋转之前（SAR 描述的是存储像素本身的物理长宽比）。
4. **容器 DisplayMatrix / EXIF Orientation / 老式 `rotate` tag**：
   - 解析优先级：
     1. `AVFrame` side data `AV_FRAME_DATA_DISPLAYMATRIX`（如 JPEG EXIF 解码帧）
     2. `AVStream::codecpar->coded_side_data` 的 `AV_PKT_DATA_DISPLAYMATRIX`（MP4/MOV `tkhd` 矩阵）
     3. 兜底 `stream->metadata["rotate"]`（老式容器 tag；注意其本身存的是**顺时针**角度）
   - 若 `rotation_cw` 为 `90` 或 `270`，最终展示宽高互换 $(W_{\text{display}}, H_{\text{display}}) = (H_2, W_2)$；`0` 或 `180` 则保持 $(W_2, H_2)$；镜像翻转不改变宽高。

---

## 2. DisplayMatrix 数学约定与 8 方向（$D_4$）无损拆解

MP4 `tkhd` 3×3 矩阵按行主序存储为 9 个 `int32_t`（前两列 16.16 定点，第三列 2.30 定点）：

$$
\begin{pmatrix} p & q & 1 \end{pmatrix}
\begin{pmatrix} a & b & u \\ c & d & v \\ x & y & w \end{pmatrix}
= z \begin{pmatrix} p' & q' & 1 \end{pmatrix}
$$

- **语义**：正向展示变换（把存储帧变到正确展示方向需要施加的变换），左上角原点，$p$ 向右、$q$ 向下；忽略可能被封装器写错的平移项 $(x, y)$，输出矩形统一重新对齐到 $(0, 0)$。
- **FFmpeg 符号陷阱**：`av_display_rotation_get(matrix)` 返回**逆时针（CCW）**角度（顺时针 90° 返回 `-90.0`），需取反 `-ccw` 才是顺时针角；且它不报告镜像翻转。
- **与 `TransformStage` 顺序精确对齐的拆解算法**（`TransformStage` 固定顺序为：**裁剪 → 缩放(SAR) → 翻转 → 旋转**）：
  - 计算左上 2×2 行列式 $\det = a \cdot d - b \cdot c$（使用 `double` 防定点溢出）。
  - 若 $\det \ge 0$：`flip_horizontal = false`，直接用 `-av_display_rotation_get(m)` 归约到 `{0, 90, 180, 270}`。
  - 若 $\det < 0$：`flip_horizontal = true`，将矩阵副本第 0 行 `(m[0], m[1])` 取反（等价于在行向量约定下左乘水平翻转矩阵 $H = \operatorname{diag}(-1, 1, 1)$ 抵消前置水平翻转，使 $\det > 0$ 变为纯旋转），再求 `-av_display_rotation_get(m_unflipped)`。
  - 该拆解唯一且无损覆盖全部 8 种正交姿态（包括 EXIF Orientation 1–8 与手机前置镜像视频）。

---

## 3. 架构取舍：为何不把源旋转留给 Compositor，而是前置归一化？

讨论对比了两种落地方案：

| 方案 | 优点 | 风险与限制 |
| --- | --- | --- |
| **A. 透传到 Compositor / GPU 采样处理** | 省一次中间缓冲读写；可与用户缩放合并采样 | 1. **破坏 Milestone 3 独立 Effect 组件契约**：所有方向敏感特效（运动模糊、扫光、渐变、转场、蒙版、AI 视觉坐标）都会因底层纹理躺倒而歪 90°，被迫每个 Shader 各自处理源方向；<br>2. **坐标系耦合**：用户的 `Crop`、`FillMode`、`LayerTransform` 全部定义在展示坐标系，推迟纠偏需反复在存储/展示坐标系间反算；<br>3. **当前 CPU 渲染器退化**：`DesktopCpuRenderer` 仅支持轴对齐 SIMD 快速路径，通用仿射按列采样会产生严重 Cache Miss；<br>4. 难以隔离不同平台硬解（如 Android `SurfaceTexture` 自带矩阵）的差异。 |
| **B. 架构契约前置归一化（采用）** | 1. 进入 `Effect` / `Compositor` 的每路纹理**永远保证是标准正向展示坐标系**（`rotation=0, flip=false, SAR=1:1`）；<br>2. `Player` / `Grabber` / `Exporter` 共用 `VideoFlow`，一次修复全链路生效；<br>3. 导出端像素已旋正且不写二次 `DISPLAYMATRIX`，跨播放器零二次旋转风险。 | CPU 阶段对非 0° 或非 1:1 SAR 素材多一次帧变换（通过按需插入 + 16×16 分块转置将开销压至 ~0.5ms 级别；0° 方形像素素材零开销跳过）。 |

### 向 Milestone 3/5 GPU 管线的无缝演进
- **当前 CPU 阶段**：
  - `VideoFlow` 链为 `Demux → VideoDecode → ColorConvert → [TransformStage(按需)] → Upload → Compositor`。
  - `TransformStage` 的固有顺序 **裁剪 → 缩放(SAR) → 翻转 → 旋转** 与规范 100% 一致；纯旋转/翻转走 16×16 分块转置快速路径；`rotation_cw == 0 && !flip_horizontal && sar == 1:1` 时不插入该阶段。
  - 静态图片轨由各 `IImageDecoder`（WIC / ImageIO / `FFmpegSoftImageDecoder`）在解码期直接输出已旋正（含镜像）的 BGRA8，零 `VideoFlow` 结构变动。
- **未来 GPU 阶段**：
  - GPU 管线原本就需要一个前置 **Input Normalize Pass**（执行 `NV12/P010 → RGBA` 色转与 `HDR → SDR` 色调映射）；届时只需把 `Rotate / Flip / SAR` 免费合并进该 Pass 的 UV 采样中，**同时实现 0 额外 Pass、0 额外显存，并严格保持“下游 Effect / Compositor 永远拿到正向展示纹理”的架构契约不变**。
