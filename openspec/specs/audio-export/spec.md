# audio-export Specification

## Purpose

定义跨平台 AAC-LC 软件音频编码后端：把交错 float32 样本编码为带所有权的压缩音频包，向容器层提供流参数，并给出明确的错误诊断与依赖边界。

## Requirements

### Requirement: 音频编码输出

音频编码后端 SHALL 使用跨平台的软件 AAC-LC 编码实现，把交错 float32 样本编码为压缩音频包。

音频包的呈现时间戳 MUST 由已提交样本数与采样率推导，MUST NOT 由调用方任意指定。

编码器 SHALL 支持冲刷（flush）以输出其内部延迟的尾帧；冲刷后 MUST NOT 再接受新样本。

编码器 SHALL 提供状态重设入口，清空未取包、样本计数与上一段编码的内部状态。

#### Scenario: 编码帧数与时间戳

- **WHEN** 以 48kHz 提交 N 个样本并执行冲刷
- **THEN** 输出音频包的总样本数与 N 一致（允许按编码帧长补齐的静音样本）
- **THEN** 各包呈现时间戳按样本数线性递增，不出现回退

#### Scenario: 冲刷尾帧

- **WHEN** 提交的样本数不是编码帧长的整数倍后执行冲刷
- **THEN** 尾帧被写出，不丢失末尾样本

#### Scenario: 重设后编码

- **WHEN** 定位或 epoch 变更后调用编码器重设入口
- **THEN** 后续输出不包含变更前的残留帧

### Requirement: 音频流参数导出

编码器 SHALL 在成功打开后提供采样率、声道数、帧时长与 AudioSpecificConfig（extradata）。

导出的流参数 MUST 与编码器实际配置一致，并可由容器封装与读取链无损往返。

#### Scenario: 流参数经容器往返

- **WHEN** 使用编码器提供的流参数封装音频包并重新打开容器
- **THEN** 读回的编码格式、采样率、声道数、帧时长与 AudioSpecificConfig 和编码器导出值一致

### Requirement: 音频编码错误诊断

编码器打开失败或配置不受支持时 SHALL 返回 `audio_encode_config_unsupported`。

样本提交、编码或冲刷失败时 SHALL 返回 `audio_encode_failed`，并记录包含当前 token 上下文与底层原因的诊断信息。

#### Scenario: 不支持的编码配置

- **WHEN** 使用 AAC-LC 不支持的采样率配置编码器
- **THEN** 返回 `audio_encode_config_unsupported`
- **THEN** 诊断日志包含当前 token 与 FFmpeg 打开失败原因

#### Scenario: 编码提交失败

- **WHEN** FFmpeg 在样本提交或编码过程中返回失败
- **THEN** 返回 `audio_encode_failed`
- **THEN** 诊断日志包含当前 token 与底层失败原因

### Requirement: 音频编码依赖边界

音频编码实现 SHALL 与容器层同属唯一允许使用第三方多媒体库的代码区域。

核心层、硬件抽象层与平台层 MUST NOT 包含该库的头文件，也 MUST NOT 链接其库文件。

音频编码 MUST NOT 引入新的平台接口；平台差异只允许出现在设备音频输出。

#### Scenario: 依赖边界检查

- **WHEN** 检查核心层与硬件抽象层的头文件与链接依赖
- **THEN** 不包含音频编解码库头文件
- **THEN** 音频编码不引入新的平台接口
