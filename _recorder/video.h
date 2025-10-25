#pragma once
#include <iostream>
#include <queue>
#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libavutil/opt.h>
#include <libavdevice/avdevice.h>
}

// Frame buffer queue for passing frames between capture and encode threads
class FrameQueue
{
public:
	void push(AVFrame* frame) {
		std::lock_guard<std::mutex> lock(mtx);
		// If queue is too long, drop the oldest frame
		if (queue.size() >= max_size) {
			AVFrame* old_frame = queue.front();
			queue.pop();
			av_frame_free(&old_frame);
		}
		queue.push(frame);
		cv.notify_one();
	}

	AVFrame* pop(int timeout_ms = 100) {
		std::unique_lock<std::mutex> lock(mtx);
		if (cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
			[this] { return !queue.empty(); })) {
			AVFrame* frame = queue.front();
			queue.pop();
			return frame;
		}
		return nullptr;
	}

	size_t size() {
		std::lock_guard<std::mutex> lock(mtx);
		return queue.size();
	}

	void clear() {
		std::lock_guard<std::mutex> lock(mtx);
		while (!queue.empty()) {
			AVFrame* frame = queue.front();
			queue.pop();
			av_frame_free(&frame);
		}
	}

private:
	std::queue<AVFrame*> queue;
	std::mutex mtx;
	std::condition_variable cv;
	size_t max_size = 30; // Max buffer for 1 second of frames
};

class Recorder
{
public:
	Recorder(std::string& _outpath, std::string& _device_name,
		int _width, int _height, int _fps, int _max_duration_sec = 0);
	int start();
	~Recorder();
	int init_encoder();
	void init_input();
	void CaptureLoop();
	void EncodeLoop();
	void Stop();
	void WaitForCompletion();
	void Clean_up();

private:
	int width = 1280;
	int height = 720;
	int fps = 15;
	int input_index = -1;
	int index = -1;
	int max_duration_sec = 0;
	std::string outpath;
	std::string device_name;
	std::atomic<bool> is_running = false;
	std::atomic<bool> is_cleaned = false;

	AVFormatContext* fmtctx_input = nullptr;
	AVFormatContext* avformatCtx = nullptr;
	AVCodecContext* codecCtx = nullptr;
	AVCodecContext* dec_ctx = nullptr;
	AVStream* video_stream = nullptr;

	SwsContext* swsctx = nullptr;
	FrameQueue frame_queue;
	
	std::thread* capture_thread = nullptr;
	std::thread* encode_thread = nullptr;
};
