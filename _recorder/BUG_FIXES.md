# Bug 修复说明

## 🐛 问题 1：程序关闭后视频文件无法播放

### 问题描述
当你关闭程序后，使用 `ffplay` 或其他播放器无法播放生成的 MP4 文件。

### 根本原因

MP4 文件格式需要两个关键步骤：
1. **写入文件头** (`avformat_write_header`) - 在开始录制时写入
2. **写入文件尾** (`av_write_trailer`) - 在结束录制时写入

文件尾包含：
- **moov atom**（索引信息） - 告诉播放器每一帧在文件中的位置
- 视频元数据（时长、帧率等）
- 关键帧索引（用于快进/快退）

**原来的代码问题**：
```cpp
// 在 start() 中
std::thread capture_t(&Recorder::CaptureLoop, this);
capture_t.detach();  // ❌ 分离线程！

std::thread encode_t(&Recorder::EncodeLoop, this);
encode_t.detach();   // ❌ 分离线程！
```

**问题**：
- `detach()` 使线程独立运行，主程序不会等待它们完成
- 当你按 Ctrl+C 或关闭程序时，主程序立即退出
- 析构函数 `~Recorder()` 被调用，但此时线程可能还在运行
- `av_write_trailer` 可能没有被正确执行
- 结果：**MP4 文件没有索引信息，无法播放**

### 修复方案

#### 1. 保留线程对象（不再 detach）

```cpp
// video.h
class Recorder {
private:
    std::thread* capture_thread = nullptr;
    std::thread* encode_thread = nullptr;
};
```

#### 2. 在 start() 中创建线程但不分离

```cpp
int Recorder::start() {
    // 不再使用 detach()，保留线程对象
    capture_thread = new std::thread(&Recorder::CaptureLoop, this);
    encode_thread = new std::thread(&Recorder::EncodeLoop, this);
    return 0;
}
```

#### 3. 添加 WaitForCompletion() 函数

```cpp
void Recorder::WaitForCompletion() {
    // 等待采集线程完成
    if (capture_thread && capture_thread->joinable()) {
        capture_thread->join();  // ✅ 阻塞等待线程完成
        delete capture_thread;
        capture_thread = nullptr;
    }
    
    // 等待编码线程完成
    if (encode_thread && encode_thread->joinable()) {
        encode_thread->join();   // ✅ 阻塞等待线程完成
        delete encode_thread;
        encode_thread = nullptr;
    }
}
```

#### 4. 在析构函数中等待线程

```cpp
Recorder::~Recorder() {
    Stop();               // 设置 is_running = false
    WaitForCompletion();  // ✅ 等待线程完成
    Clean_up();           // 调用 av_write_trailer
}
```

### 执行流程对比

**修复前（错误）**：
```
用户按 Ctrl+C
  ↓
主程序退出
  ↓
~Recorder() 被调用
  ↓
Clean_up() 被调用
  ↓
av_write_trailer() 被调用 ❌ 但线程可能还在写入数据
  ↓
文件被关闭 ❌ 索引信息不完整
```

**修复后（正确）**：
```
用户按 Ctrl+C
  ↓
Stop() 设置 is_running = false
  ↓
~Recorder() 被调用
  ↓
WaitForCompletion() ✅ 等待采集线程完成
  ↓
WaitForCompletion() ✅ 等待编码线程完成（已刷新编码器）
  ↓
Clean_up() 被调用
  ↓
av_write_trailer() 被调用 ✅ 所有数据已写入完毕
  ↓
文件被关闭 ✅ 索引信息完整
```

---

## 🐛 问题 2：程序会一直录制下去

### 问题描述
如果不主动按 Enter 停止程序，它会一直录制下去，直到磁盘满或手动强制关闭。

### 根本原因

原来的代码只有一个停止条件：
```cpp
while (is_running.load()) {
    // 采集帧...
}
```

只有当用户主动调用 `Stop()` 时，`is_running` 才会变成 `false`。

### 修复方案

#### 1. 添加时长限制参数

```cpp
// video.h
class Recorder {
private:
    int max_duration_sec = 0; // 0 表示无限制
};

// 构造函数
Recorder(std::string& _outpath, std::string& _device_name,
         int _width, int _height, int _fps, 
         int _max_duration_sec = 0);  // 新增参数
```

#### 2. 在采集循环中检查时长

```cpp
void Recorder::CaptureLoop() {
    auto start_time = std::chrono::steady_clock::now();
    
    while (is_running.load()) {
        // 检查是否超过最大录制时长
        if (max_duration_sec > 0) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                now - start_time).count();
            
            if (elapsed >= max_duration_sec) {
                std::cout << "[采集] 达到最大录制时长，停止" << std::endl;
                is_running.store(false);  // ✅ 自动停止
                break;
            }
        }
        
        // 采集帧...
    }
}
```

#### 3. 在 main() 中添加 -t 参数

```cpp
int max_duration = 0;

// 解析命令行参数
else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
    max_duration = std::stoi(argv[i + 1]);
    i++;
}

// 创建 Recorder 时传入时长
Recorder capture(output_path, device_name, width, height, fps, max_duration);
```

### 使用示例

```bash
# 录制 10 秒
_recorder.exe -t 10

# 录制 1 分钟
_recorder.exe -t 60

# 无限制录制（等待用户按 Enter）
_recorder.exe -t 0
# 或
_recorder.exe
```

---

## ✅ 验证修复

### 测试 1：验证文件可以播放

```bash
# 录制 10 秒
_recorder.exe -t 10 -o test.mp4

# 使用 ffplay 播放
C:\ffmpeg\bin\ffplay.exe test.mp4
```

**期望结果**：视频应该能正常播放，没有错误。

### 测试 2：验证自动停止

```bash
# 录制 5 秒
_recorder.exe -t 5 -o test2.mp4
```

**期望结果**：
- 程序应该在 5 秒后自动停止
- 日志应显示：`[采集] 达到最大录制时长，停止`
- 生成的视频文件应该恰好 5 秒左右

### 测试 3：验证文件完整性

```bash
# 使用 ffprobe 检查文件信息
C:\ffmpeg\bin\ffprobe.exe -v error -show_format -show_streams test.mp4
```

**期望结果**：
- 应该显示完整的视频信息（编解码器、分辨率、时长等）
- 不应该有任何错误或警告

---

## 📊 技术细节

### MP4 文件结构

```
[ftyp] 文件类型
[mdat] 视频数据 ← avcodec_send_frame + av_interleaved_write_frame
[moov] 索引信息 ← av_write_trailer ⚠️ 关键！
  ├─ mvhd (视频头)
  ├─ trak (轨道信息)
  │   ├─ tkhd (轨道头)
  │   ├─ mdia (媒体信息)
  │   └─ stbl (样本表) ← 每一帧的位置和时间戳
  └─ ...
```

**如果缺少 moov**：
- 播放器找不到帧的位置
- 无法计算视频时长
- 无法拖动进度条
- 大多数播放器直接拒绝播放

### FFmpeg 函数调用顺序

**正确的顺序**：
```cpp
1. avformat_alloc_output_context2()  // 创建输出上下文
2. avformat_new_stream()             // 创建视频流
3. avcodec_alloc_context3()          // 创建编码器上下文
4. avcodec_open2()                   // 打开编码器
5. avio_open()                       // 打开输出文件
6. avformat_write_header() ✅        // 写入文件头
7. [循环] avcodec_send_frame()       // 编码帧
8. [循环] avcodec_receive_packet()   // 接收编码包
9. [循环] av_interleaved_write_frame() // 写入帧数据
10. avcodec_send_frame(NULL)         // 刷新编码器
11. av_write_trailer() ✅            // 写入文件尾（索引）
12. avio_closep()                    // 关闭文件
13. avformat_free_context()          // 释放上下文
```

**如果步骤 11 (av_write_trailer) 没有执行**：
- 文件头有了，但没有索引
- 就像一本书有目录但没有页码
- 播放器无法使用

---

## 🎯 总结

| 问题 | 原因 | 修复 | 效果 |
|------|------|------|------|
| 文件无法播放 | 线程 detach，av_write_trailer 未执行 | 线程 join，等待完成 | ✅ 文件可正常播放 |
| 无限录制 | 没有时长限制 | 添加 -t 参数 | ✅ 自动停止录制 |

### 关键要点

1. **线程管理**：
   - ❌ 不要对重要线程使用 `detach()`
   - ✅ 使用 `join()` 等待线程完成

2. **资源清理**：
   - ❌ 不要在线程运行时清理资源
   - ✅ 先停止线程，再清理资源

3. **MP4 文件**：
   - ❌ 必须调用 `av_write_trailer()`
   - ✅ 在所有数据写入完成后调用

4. **录制控制**：
   - ❌ 不要让程序无限运行
   - ✅ 提供时长限制或停止机制

现在你的程序应该：
- ✅ 生成可播放的 MP4 文件
- ✅ 支持自动停止（-t 参数）
- ✅ 支持手动停止（按 Enter）
- ✅ 正确清理所有资源
- ✅ 不会出现崩溃或文件损坏








