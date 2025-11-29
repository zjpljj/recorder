# 编译和运行说明

## 修改内容

已将 `_recorder.exe` 从发送 H.264 裸流改为发送标准 RTP 包，符合 RFC 6184 规范。

### 主要修改：

1. **添加 RTP 头部封装**
   - 实现了标准的 RTP 头部结构（12字节）
   - 包含版本、序列号、时间戳、SSRC等字段

2. **实现 H.264 RTP Payload 格式**
   - **Single NAL Unit Mode**：小于 MTU 的 NAL 单元直接发送
   - **FU-A 分片模式**：大于 MTU 的 NAL 单元分片发送
   - 正确设置 S（Start）和 E（End）标志位

3. **时间戳管理**
   - 使用 90kHz RTP 时钟
   - 根据帧的 PTS 计算正确的时间戳

## 编译步骤

### 方法 1：使用 Visual Studio（推荐）

1. 打开 Visual Studio 2022
2. 打开解决方案：`D:\english\_recorder\_recorder.sln`
3. 选择配置：**Debug** 或 **Release**
4. 选择平台：**x64**
5. 右键点击 `_recorder` 项目 -> **重新生成**
6. 编译完成后，可执行文件位于：
   - Debug: `D:\english\_recorder\x64\Debug\_recorder.exe`
   - Release: `D:\english\_recorder\x64\Release\_recorder.exe`

### 方法 2：使用命令行

打开 **Developer Command Prompt for VS 2022**，然后执行：

```cmd
cd D:\english\_recorder
msbuild _recorder.sln /p:Configuration=Debug /p:Platform=x64 /t:_recorder:Rebuild
```

## 运行步骤

### 1. 启动 RTSP 服务器

```cmd
cd D:\english\BXC_RtspServer5\BXC_RtspServer5\windows\x64\Debug
BXC_RtspServer.exe -n -p 9000
```

### 2. 启动推流程序

```cmd
cd D:\english\_recorder\x64\Debug
_recorder.exe -s 127.0.0.1 -p 9000
```

参数说明：
- `-s <IP>`：RTSP 服务器 IP（默认：127.0.0.1）
- `-p <端口>`：UDP 推流端口（默认：9000）
- `-d <设备>`：摄像头设备名称（默认：自动选择）
- `-w <宽度>`：视频宽度（默认：1280）
- `-h <高度>`：视频高度（默认：720）
- `-f <帧率>`：视频帧率（默认：30）
- `-t <秒数>`：最大录制时长（默认：0=无限制）

### 3. 播放视频流

使用 ffplay 或 VLC 播放：

```cmd
ffplay -rtsp_transport tcp rtsp://127.0.0.1:8554/live
```

或

```cmd
vlc rtsp://127.0.0.1:8554/live
```

## 验证 RTP 封装

现在 `_recorder.exe` 发送的是标准 RTP 包，RTSP 服务器应该能够：

1. 正确解析 RTP 头部
2. 提取 H.264 payload
3. 重组 FU-A 分片
4. 转发给 RTSP 客户端

你应该能够在 RTSP 服务器日志中看到：
- `Received single NAL unit, type=X, size=Y`（单个 NAL 单元）
- `FU-A start, type=X`（FU-A 分片开始）
- `FU-A end, complete NAL size=Y`（FU-A 分片结束）

而不是之前的错误：
- ❌ `Invalid RTP payload size: -XXXXX`
- ❌ `Unsupported RTP NAL type: 0, 25, 26, 27, 29, 30, 31`

## 故障排除

如果仍然看到错误：

1. **检查编译是否成功**：确保使用了最新编译的 `_recorder.exe`
2. **检查端口**：确保 UDP 端口 9000 没有被占用
3. **检查防火墙**：允许 UDP 9000 端口通信
4. **查看日志**：观察 RTSP 服务器和 _recorder 的日志输出

## 技术细节

### RTP 头部格式（12字节）

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|V=2|P|X|  CC   |M|     PT      |       sequence number         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                           timestamp                           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|           synchronization source (SSRC) identifier            |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

### H.264 RTP Payload 类型

- **1-23**：Single NAL Unit Packet（单个完整 NAL 单元）
- **24**：STAP-A（多个小 NAL 单元聚合）
- **28**：FU-A（大 NAL 单元分片）

### FU-A 格式

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
| FU indicator  |   FU header   |                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+                               |
|                                                               |
|                         FU payload                            |
|                                                               |
|                               +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                               :...OPTIONAL RTP padding        |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

FU header:
- S (1 bit): Start bit（第一个分片）
- E (1 bit): End bit（最后一个分片）
- R (1 bit): Reserved（必须为0）
- Type (5 bits): NAL 单元类型


