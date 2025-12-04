#pragma once
#include <iostream>
#include <queue>
#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif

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
	Recorder(std::string& _server_ip, int _server_port, std::string& _device_name,
		int _width, int _height, int _fps, int _max_duration_sec = 0);
	int start();
	~Recorder();
	int init_encoder();
	void init_input();
	void init_udp_socket();
	void CaptureLoop();
	void EncodeLoop();
	void Stop();
	void WaitForCompletion();
	void Clean_up();
	void send_h264_data(uint8_t* data, int size);
	void send_rtp_packet(uint8_t* payload, int payload_size, bool marker);

private:
	int width = 1280;
	int height = 720;
	int fps = 15;
	int input_index = -1;
	int max_duration_sec = 0;
	std::string server_ip;
	int server_port;
	std::string device_name;
	std::atomic<bool> is_running = false;
	std::atomic<bool> is_cleaned = false;
	
	// UDP socket for streaming
#ifdef _WIN32
	SOCKET udp_socket = INVALID_SOCKET;
#else
	int udp_socket = -1;
#endif
	struct sockaddr_in server_addr;
	uint32_t current_timestamp = 0;
	std::chrono::steady_clock::time_point encode_start_time;
	
	std::vector<uint8_t> mFuPayload;  // FU-A buffer

	AVFormatContext* fmtctx_input = nullptr;
	AVCodecContext* codecCtx = nullptr;
	AVCodecContext* dec_ctx = nullptr;

	SwsContext* swsctx = nullptr;
	FrameQueue frame_queue;
	
	std::thread* capture_thread = nullptr;
	std::thread* encode_thread = nullptr;
};
