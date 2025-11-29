#include"video.h"
#include<chrono>
#include<iomanip>
#include<vector>

Recorder::Recorder(std::string& _server_ip, int _server_port, std::string& _device_name,
	int _width, int _height, int _fps, int _max_duration_sec)
{
	server_ip = _server_ip; 
	server_port = _server_port;
	device_name = _device_name;
	width = _width; 
	height = _height; 
	fps = _fps;
	max_duration_sec = _max_duration_sec;

#ifdef _WIN32
	// Windows初始化Winsock
	WSADATA wsaData;
	if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
		throw std::runtime_error("WSAStartup失败");
	}
#endif
}

Recorder::~Recorder()
{
	if (!is_cleaned.load()) {
		Stop();
		WaitForCompletion(); // 等待线程完成
		Clean_up();
	}
}

void Recorder::init_udp_socket()
{
	// 创建UDP socket
#ifdef _WIN32
	udp_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (udp_socket == INVALID_SOCKET) {
		throw std::runtime_error("创建UDP socket失败");
	}
#else
	udp_socket = socket(AF_INET, SOCK_DGRAM, 0);
	if (udp_socket < 0) {
		throw std::runtime_error("创建UDP socket失败");
	}
#endif

	// 配置服务器地址
	memset(&server_addr, 0, sizeof(server_addr));
	server_addr.sin_family = AF_INET;
	server_addr.sin_port = htons(server_port);
	inet_pton(AF_INET, server_ip.c_str(), &server_addr.sin_addr);

	std::cout << "[UDP] 已配置推流目标: " << server_ip << ":" << server_port << std::endl;
}

int Recorder::start()
{
	init_input();
	init_udp_socket();
	init_encoder();
	
	is_running.store(true);
	
	// 启动采集线程（不再detach，保留线程对象）
	capture_thread = new std::thread(&Recorder::CaptureLoop, this);
	
	// 启动编码线程
	encode_thread = new std::thread(&Recorder::EncodeLoop, this);

	return 0;
}
int Recorder::init_encoder()
{
	//获取编码器 - 优先使用硬件编码
	const AVCodec* codec = nullptr;
	bool use_hw = false;
	
	// 尝试硬件编码器（按优先级）
	const char* hw_encoders[] = {"h264_amf", "h264_qsv", "h264_nvenc", nullptr};
	const char* hw_names[] = {"AMD AMF", "Intel QSV", "NVIDIA NVENC"};
	
	for (int i = 0; hw_encoders[i] != nullptr; i++) {
		codec = avcodec_find_encoder_by_name(hw_encoders[i]);
		if (codec) {
			std::cout << "[编码器] 使用 " << hw_names[i] << " 硬件编码" << std::endl;
			use_hw = true;
			break;
		}
	}
	
	// 回退到软件编码
	if (!codec) {
		codec = avcodec_find_encoder(AV_CODEC_ID_H264);
		std::cout << "[编码器] 使用软件编码（性能较差）" << std::endl;
		use_hw = false;
	}
	
	codecCtx = avcodec_alloc_context3(codec);
	if (!codecCtx) throw std::runtime_error("编码器上下文申请失败...\n");

	//配置编码参数 - 针对RTP推流优化
	codecCtx->width = width;
	codecCtx->height = height;
	codecCtx->time_base = { 1, fps };
	codecCtx->framerate = { fps, 1 };
	codecCtx->gop_size = fps * 2;  // 2秒一个GOP（可根据需要调整）
	codecCtx->max_b_frames = 0; // 禁用B帧减少延迟
	codecCtx->pix_fmt = AV_PIX_FMT_YUV420P;
	codecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	
	// 不使用 GLOBAL_HEADER，让 SPS/PPS 在每个关键帧前发送（in-band）
	// 这对于 RTP 流非常重要
	// codecCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

	//根据编码器类型设置参数
	AVDictionary* codec_options = nullptr;
	
	if (use_hw) {
		const char* codec_name = codec->name;
		if (strcmp(codec_name, "h264_amf") == 0) {
			// AMD AMF 参数 - 优化实时流
			av_dict_set(&codec_options, "usage", "lowlatency", 0);
			av_dict_set(&codec_options, "quality", "balanced", 0);
			av_dict_set(&codec_options, "rc", "cbr", 0); // 恒定比特率适合流媒体
			av_dict_set(&codec_options, "bitrate", "2M", 0);
			av_dict_set(&codec_options, "header_insertion_mode", "idr", 0); // 在每个IDR帧前插入SPS/PPS
		}
		else if (strcmp(codec_name, "h264_qsv") == 0) {
			// Intel QSV 参数
			av_dict_set(&codec_options, "preset", "veryfast", 0);
			av_dict_set(&codec_options, "look_ahead", "0", 0);
			av_dict_set(&codec_options, "repeat_pps", "1", 0); // 重复PPS
		}
		else if (strcmp(codec_name, "h264_nvenc") == 0) {
			// NVIDIA NVENC 参数
			av_dict_set(&codec_options, "preset", "p1", 0);
			av_dict_set(&codec_options, "tune", "ull", 0);
			av_dict_set(&codec_options, "zerolatency", "1", 0);
			av_dict_set(&codec_options, "forced-idr", "1", 0); // 强制IDR帧
		}
	}
	else {
		// 软件编码参数 - 优化实时流
		av_dict_set(&codec_options, "preset", "ultrafast", 0);
		av_dict_set(&codec_options, "tune", "zerolatency", 0);
		av_dict_set(&codec_options, "profile", "baseline", 0); // baseline profile
		av_dict_set(&codec_options, "threads", "2", 0);
		// repeat-headers=1 确保 SPS/PPS 在每个关键帧前发送
		av_dict_set(&codec_options, "x264-params", "rc-lookahead=0:sync-lookahead=0:me=dia:subme=1:ref=1:repeat-headers=1", 0);
	}
	
	//打开编码器
	if (avcodec_open2(codecCtx, codec, &codec_options) < 0)
		throw std::runtime_error("打开编码器失败...\n");
	av_dict_free(&codec_options);
	
	// 尝试从编码器 extradata 中提取 SPS/PPS（如果可用）
	// 注意：某些编码器（如 x264）可能只有在编码第一帧后才生成 extradata
	if (codecCtx->extradata && codecCtx->extradata_size > 0) {
		std::cout << "[编码器] 检测到 extradata，大小: " << codecCtx->extradata_size << " 字节" << std::endl;
		// extradata 格式通常是 Annex-B 格式（带起始码的 SPS/PPS）
		// 我们会在第一个 IDR 帧时发送，所以这里不需要单独发送
	}
	
	// 初始化缩放器（将在采集线程中使用）
	AVCodecParameters* pmts = fmtctx_input->streams[input_index]->codecpar;
	swsctx = sws_getContext(pmts->width, pmts->height, (AVPixelFormat)pmts->format, width, height,
		codecCtx->pix_fmt, SWS_BICUBIC, nullptr, nullptr, nullptr);
	if (!swsctx) throw std::runtime_error("申请颜色转换器失败...\n");
	
	// 初始化解码器
	const AVCodec* dec_codec = avcodec_find_decoder(fmtctx_input->streams[input_index]->codecpar->codec_id);
	if (!dec_codec)
		throw std::runtime_error("未找到解码器...\n");
	
	dec_ctx = avcodec_alloc_context3(dec_codec);
	if (!dec_ctx)
		throw std::runtime_error("解码器上下文申请失败...\n");
	
	if (avcodec_parameters_to_context(dec_ctx, fmtctx_input->streams[input_index]->codecpar) < 0) {
		avcodec_free_context(&dec_ctx);
		throw std::runtime_error("解码器参数复制失败...\n");
	}
	
	if (avcodec_open2(dec_ctx, dec_codec, nullptr) < 0) {
		avcodec_free_context(&dec_ctx);
		throw std::runtime_error("解码器打开失败...\n");
	}
	
	std::cout << "[初始化] H.264编码器初始化完成（RTP推流模式）" << std::endl;
	return 0;
}
void Recorder::init_input()
{
	avdevice_register_all();
	std::cout << "FFmpeg version: " << av_version_info() << std::endl;
	std::cout << "av_find_input_format(\"dshow\") = "
		<< (av_find_input_format("dshow") ? "success" : "failed") << std::endl;

	const AVInputFormat* input_fmt = av_find_input_format("dshow");
	if (!input_fmt) throw std::runtime_error("输入格式未找到...\n");

	// 构造正确的 dshow 输入 URL
	std::string input_url = "video=" + (device_name.empty() ? "USB Video Device" : device_name);

	AVDictionary* options = nullptr;
	
	av_dict_set(&options, "video_size", (std::to_string(width) + "x" + std::to_string(height)).c_str(), 0);
	av_dict_set(&options, "framerate", std::to_string(fps).c_str(), 0);
	// 不指定 pixel_format，让摄像头使用默认格式
	// av_dict_set(&options, "pixel_format", "yuyv422", 0);
	// 增大缓冲区防止丢帧
	av_dict_set(&options, "rtbufsize", "134217728", 0); // 128MB
	// 低延迟设置
	av_dict_set(&options, "fflags", "nobuffer", 0);
	av_dict_set(&options, "analyzeduration", "0", 0);
	av_dict_set(&options, "probesize", "32768", 0);
	

	int ret = avformat_open_input(&fmtctx_input, input_url.c_str(), input_fmt, &options);
	av_dict_free(&options); // 正确释放 AVDictionary

	if (ret < 0) {
		char errbuf[256];
		av_strerror(ret, errbuf, sizeof(errbuf));
		throw std::runtime_error(std::string("打开设备失败: ") + errbuf);
	}

	if (avformat_find_stream_info(fmtctx_input, nullptr) < 0)
		throw std::runtime_error("找不到流信息...\n");

	input_index = -1;
	for (unsigned int i = 0; i < fmtctx_input->nb_streams; ++i) {
		if (fmtctx_input->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
			input_index = i;
			break;
		}
	}
	if (input_index == -1)
		throw std::runtime_error("未能找到输入视频流...\n");
}

void Recorder::Stop()
{
	is_running.store(false);
}

void Recorder::WaitForCompletion()
{
	// 等待采集线程完成
	if (capture_thread && capture_thread->joinable()) {
		capture_thread->join();
		delete capture_thread;
		capture_thread = nullptr;
	}
	
	// 等待编码线程完成
	if (encode_thread && encode_thread->joinable()) {
		encode_thread->join();
		delete encode_thread;
		encode_thread = nullptr;
	}
	
	std::cout << "[清理] 所有线程已结束" << std::endl;
}

// RTP 头部结构
struct RTPHeader {
	uint8_t vpxcc;      // V(2), P(1), X(1), CC(4)
	uint8_t mpt;        // M(1), PT(7)
	uint16_t seq;       // 序列号
	uint32_t timestamp; // 时间戳
	uint32_t ssrc;      // 同步源标识符
};

void Recorder::send_rtp_packet(uint8_t* payload, int payload_size, bool marker)
{
	static uint16_t seq_num = 0;
	static uint32_t ssrc = 0x12345678; // 固定SSRC
	static int packet_count = 0;
	static auto last_debug_time = std::chrono::steady_clock::now();
	
	// 创建RTP包缓冲区
	uint8_t rtp_packet[65536];
	RTPHeader* rtp_header = (RTPHeader*)rtp_packet;
	
	// 填充RTP头部
	rtp_header->vpxcc = 0x80;  // V=2, P=0, X=0, CC=0
	rtp_header->mpt = (marker ? 0x80 : 0x00) | 96;  // M=marker, PT=96 (H.264)
	rtp_header->seq = htons(seq_num);
	rtp_header->timestamp = htonl(current_timestamp);
	rtp_header->ssrc = htonl(ssrc);
	
	// 复制payload
	memcpy(rtp_packet + 12, payload, payload_size);
	
	// 发送RTP包
	int total_size = 12 + payload_size;
	int sent = sendto(udp_socket, (const char*)rtp_packet, total_size, 0,
		(struct sockaddr*)&server_addr, sizeof(server_addr));
	
	if (sent < 0) {
		std::cerr << "[RTP] 发送失败" << std::endl;
	} else {
		packet_count++;
		
		// 每2秒打印一次RTP包详细信息
		auto now = std::chrono::steady_clock::now();
		auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_debug_time).count();
		
		if (elapsed >= 2) {
			// 解析payload类型（H.264 NAL单元类型）
			uint8_t nal_type = 0;
			std::string nal_desc = "Unknown";
			
			if (payload_size > 0) {
				uint8_t first_byte = payload[0];
				nal_type = first_byte & 0x1F;
				
				// 判断是否为FU-A分片
				if (nal_type == 28) {
					// FU-A分片
					if (payload_size > 1) {
						uint8_t fu_header = payload[1];
						uint8_t actual_nal_type = fu_header & 0x1F;
						bool is_start = (fu_header & 0x80) != 0;
						bool is_end = (fu_header & 0x40) != 0;
						
						nal_desc = "FU-A分片 (NAL=" + std::to_string(actual_nal_type) + ")";
						if (is_start) nal_desc += " [开始]";
						if (is_end) nal_desc += " [结束]";
						
						// 识别实际NAL类型
						switch (actual_nal_type) {
							case 1: nal_desc += " - P帧"; break;
							case 5: nal_desc += " - IDR关键帧"; break;
							case 7: nal_desc += " - SPS"; break;
							case 8: nal_desc += " - PPS"; break;
						}
					}
				} else {
					// 单个NAL单元
					switch (nal_type) {
						case 1: nal_desc = "P帧 (Slice)"; break;
						case 5: nal_desc = "IDR关键帧"; break;
						case 6: nal_desc = "SEI补充信息"; break;
						case 7: nal_desc = "SPS (序列参数集)"; break;
						case 8: nal_desc = "PPS (图像参数集)"; break;
						case 9: nal_desc = "分隔符"; break;
						default: nal_desc = "NAL类型 " + std::to_string(nal_type);
					}
				}
			}
			
			std::cout << "\n[RTP检测] ========================================" << std::endl;
			std::cout << "[RTP] 协议版本: " << ((rtp_header->vpxcc >> 6) & 0x03) << std::endl;
			std::cout << "[RTP] 序列号: " << seq_num << std::endl;
			std::cout << "[RTP] 时间戳: " << current_timestamp << std::endl;
			std::cout << "[RTP] SSRC: 0x" << std::hex << ssrc << std::dec << std::endl;
			std::cout << "[RTP] Marker位: " << (marker ? "是" : "否") << " (帧结束标志)" << std::endl;
			std::cout << "[RTP] 载荷类型: 96 (H.264)" << std::endl;
			std::cout << "[RTP] 载荷大小: " << payload_size << " 字节" << std::endl;
			std::cout << "[RTP] RTP总大小: " << total_size << " 字节 (头部12字节 + 载荷)" << std::endl;
			std::cout << "[RTP] H.264内容: " << nal_desc << std::endl;
			std::cout << "[RTP] 已发送包数: " << packet_count << std::endl;
			std::cout << "[RTP检测] ========================================\n" << std::endl;
			
			last_debug_time = now;
		}
	}
	
	seq_num++;
}

void Recorder::send_h264_data(uint8_t* data, int size)
{
	// 处理可能包含多个NAL单元的编码包
	// FFmpeg编码器输出的包格式：起始码(3或4字节) + NAL单元数据 + 起始码 + NAL单元数据 + ...
	constexpr int MAX_RTP_PAYLOAD = 1400; // MTU - IP头 - UDP头 - RTP头
	int pos = 0;
	
	// 辅助函数：发送单个NAL单元
	auto send_single_nal = [this](uint8_t* nal_data, int nal_size) {
		if (nal_size <= 0) return;
		
		constexpr int MAX_RTP_PAYLOAD = 1400;
		uint8_t nal_type = nal_data[0] & 0x1F;
		
		if (nal_size <= MAX_RTP_PAYLOAD) {
			// 单个NAL单元包
			// Marker位：对于slice类型（1, 5）设置marker，表示访问单元结束
			// 对于SPS(7)/PPS(8)/SEI(6)，不设置marker（它们不是访问单元的最后一个NAL）
			bool marker = (nal_type == 1 || nal_type == 5); // P slice or IDR
			send_rtp_packet(nal_data, nal_size, marker);
		}
		else {
			// FU-A分片模式
			uint8_t nal_header = nal_data[0];
			uint8_t fu_indicator = (nal_header & 0xE0) | 28; // FU-A type = 28
			uint8_t fu_header = nal_type;
			
			int frag_offset = 1; // 跳过原始NAL头
			bool first_fragment = true;
			
			while (frag_offset < nal_size) {
				int fragment_size = (nal_size - frag_offset > MAX_RTP_PAYLOAD - 2) ? 
					(MAX_RTP_PAYLOAD - 2) : (nal_size - frag_offset);
				
				bool last_fragment = (frag_offset + fragment_size >= nal_size);
				
				// 构造FU-A payload（使用动态分配避免VLA问题）
				std::vector<uint8_t> fu_payload(MAX_RTP_PAYLOAD);
				fu_payload[0] = fu_indicator;
				fu_payload[1] = fu_header;
				
				// 设置S和E位
				if (first_fragment) {
					fu_payload[1] |= 0x80; // S bit
					first_fragment = false;
				}
				if (last_fragment) {
					fu_payload[1] |= 0x40; // E bit
				}
				
				// 复制数据
				memcpy(fu_payload.data() + 2, nal_data + frag_offset, fragment_size);
				
				// 发送RTP包：只有最后一个分片设置marker位
				send_rtp_packet(fu_payload.data(), fragment_size + 2, last_fragment);
				
				frag_offset += fragment_size;
			}
		}
	};
	
	// 查找并处理所有NAL单元
	while (pos < size) {
		// 跳过当前起始码（如果存在）
		int start_code_len = 0;
		if (pos < size - 3 && data[pos] == 0 && data[pos+1] == 0 && data[pos+2] == 0 && data[pos+3] == 1) {
			start_code_len = 4;
		} else if (pos < size - 2 && data[pos] == 0 && data[pos+1] == 0 && data[pos+2] == 1) {
			start_code_len = 3;
		}
		
		if (start_code_len == 0) {
			// 没有找到起始码，可能是数据损坏，跳过
			pos++;
			continue;
		}
		
		pos += start_code_len; // 跳过起始码
		int nal_start = pos;
		
		// 查找下一个起始码
		int next_start_pos = size; // 默认到数据末尾
		for (int i = pos; i < size - 2; i++) {
			if (i < size - 3 && data[i] == 0 && data[i+1] == 0 && data[i+2] == 0 && data[i+3] == 1) {
				next_start_pos = i;
				break;
			} else if (data[i] == 0 && data[i+1] == 0 && data[i+2] == 1) {
				next_start_pos = i;
				break;
			}
		}
		
		// 提取NAL单元数据（从nal_start到next_start_pos）
		int nal_size = next_start_pos - nal_start;
		if (nal_size > 0) {
			send_single_nal(data + nal_start, nal_size);
		}
		
		pos = next_start_pos; // 移动到下一个起始码位置
	}
}

void Recorder::Clean_up()
{
	// 防止重复清理
	if (is_cleaned.exchange(true)) {
		std::cout << "[清理] 已经清理过，跳过" << std::endl;
		return;
	}
	
	std::cout << "[清理] 开始清理资源..." << std::endl;
	
	// 清空帧队列
	frame_queue.clear();
	
	// 关闭UDP socket
#ifdef _WIN32
	if (udp_socket != INVALID_SOCKET) {
		closesocket(udp_socket);
		udp_socket = INVALID_SOCKET;
		std::cout << "[清理] UDP socket已关闭" << std::endl;
	}
	WSACleanup();
#else
	if (udp_socket >= 0) {
		close(udp_socket);
		udp_socket = -1;
		std::cout << "[清理] UDP socket已关闭" << std::endl;
	}
#endif
	
	// 先关闭输入（释放摄像头）
	if (fmtctx_input) {
		avformat_close_input(&fmtctx_input);
		fmtctx_input = nullptr;
		std::cout << "[清理] 摄像头已释放" << std::endl;
	}
	
	// 关闭解码器
	if (dec_ctx) {
		avcodec_free_context(&dec_ctx);
		dec_ctx = nullptr;
	}
	
	// 关闭编码器
	if (codecCtx) {
		avcodec_free_context(&codecCtx);
		codecCtx = nullptr;
	}
	
	// 关闭缩放器
	if(swsctx) {
		sws_freeContext(swsctx);
		swsctx = nullptr;
	}
	
	std::cout << "[清理] 清理完成" << std::endl;
}
void Recorder::CaptureLoop()
{
	AVPacket* packet = av_packet_alloc();
	AVFrame* input_frame = av_frame_alloc();
	if(!packet || !input_frame) {
		std::cerr << "[采集线程] 创建帧或包失败" << std::endl;
		if (packet) av_packet_free(&packet);
		if (input_frame) av_frame_free(&input_frame);
		return;
	}

	int64_t frame_count = 0;
	auto start_time = std::chrono::steady_clock::now();
	auto first_frame_time = start_time;  // 记录第一帧时间
	bool first_frame = true;
	auto last_report = std::chrono::steady_clock::now();
	
	std::cout << "[采集线程] 开始采集..." << std::endl;
	if (max_duration_sec > 0) {
		std::cout << "[采集线程] 录制时长限制: " << max_duration_sec << " 秒" << std::endl;
	}

	while (is_running.load())
	{
		// 检查是否超过最大录制时长
		if (max_duration_sec > 0) {
			auto now = std::chrono::steady_clock::now();
			auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - start_time).count();
			if (elapsed >= max_duration_sec) {
				std::cout << "[采集线程] 达到最大录制时长 " << max_duration_sec << " 秒，停止采集" << std::endl;
				is_running.store(false);
				break;
			}
		}
		
		int ret = av_read_frame(fmtctx_input, packet);
		if (ret < 0)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			continue;
		}
		
		if (packet->stream_index == input_index)
		{
			// 解码摄像头数据
			ret = avcodec_send_packet(dec_ctx, packet);
			if (ret >= 0)
			{
				ret = avcodec_receive_frame(dec_ctx, input_frame);
				if (ret == 0)
				{
					// 记录第一帧时间
					auto frame_time = std::chrono::steady_clock::now();
					if (first_frame) {
						first_frame_time = frame_time;
						first_frame = false;
					}
					
					// 计算自第一帧以来的时间（微秒）
					auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
						frame_time - first_frame_time).count();
					
					// 创建输出帧
					AVFrame* output_frame = av_frame_alloc();
					output_frame->format = codecCtx->pix_fmt;
					output_frame->width = width;
					output_frame->height = height;
					// 将实际时间转换为 PTS (time_base = 1/fps)
					// elapsed_us 微秒 -> PTS = elapsed_us * fps / 1000000
					output_frame->pts = (elapsed_us * fps) / 1000000;
					
					if (av_frame_get_buffer(output_frame, 32) >= 0)
					{
						// 缩放和颜色转换
						sws_scale(swsctx, input_frame->data, input_frame->linesize,
							0, input_frame->height, output_frame->data, output_frame->linesize);
						
						// 水平翻转（左右镜像）- 只翻转实际像素宽度
						for (int plane = 0; plane < 3; plane++) {
							int plane_width = (plane == 0) ? output_frame->width : (output_frame->width >> 1);
							int plane_height = (plane == 0) ? output_frame->height : (output_frame->height >> 1);
							uint8_t* data = output_frame->data[plane];
							
							for (int y = 0; y < plane_height; y++) {
								uint8_t* row = data + y * output_frame->linesize[plane];
								for (int x = 0; x < plane_width / 2; x++) {
									uint8_t temp = row[x];
									row[x] = row[plane_width - 1 - x];
									row[plane_width - 1 - x] = temp;
								}
							}
						}
						
						// 放入队列供编码线程处理
						frame_queue.push(output_frame);
						frame_count++;
						
						// 每秒报告一次
						auto now = std::chrono::steady_clock::now();
						if (std::chrono::duration_cast<std::chrono::seconds>(now - last_report).count() >= 5)
						{
							std::cout << "[采集] 已采集 " << frame_count << " 帧, 队列大小: " 
								      << frame_queue.size() << std::endl;
							last_report = now;
						}
					}
					else
					{
						av_frame_free(&output_frame);
					}
				}
			}
		}
		av_packet_unref(packet);
	}
	
	std::cout << "[采集线程] 采集结束，共采集 " << frame_count << " 帧" << std::endl;
	av_packet_free(&packet);
	av_frame_free(&input_frame);
	
	// 注意：不在这里关闭 fmtctx_input，统一在 Clean_up() 中释放
	// 避免重复释放导致的问题
	std::cout << "[采集线程] 采集线程退出" << std::endl;
}

void Recorder::EncodeLoop()
{
	int64_t frame_count = 0;
	int64_t bytes_sent = 0;
	auto last_report = std::chrono::steady_clock::now();
	
	// 记录编码开始时间（用于统计，不用于时间戳计算）
	encode_start_time = std::chrono::steady_clock::now();
	
	// RTP时间戳：基于帧数而不是实际时间（确保时间戳间隔固定）
	// 每帧时间戳增量 = 90000 / fps（90kHz时钟）
	uint32_t timestamp_increment = 90000 / fps;
	uint32_t frame_timestamp = 0;  // 基于帧数的时间戳
	
	std::cout << "[编码线程] 开始编码并推流..." << std::endl;
	std::cout << "[编码线程] 帧率: " << fps << " fps, 时间戳增量: " << timestamp_increment << std::endl;

	while (is_running.load() || frame_queue.size() > 0)
	{
		// 从队列获取帧
		AVFrame* frame = frame_queue.pop(100);
		if (!frame) continue;

		// 更新RTP时间戳：基于帧数（固定间隔，符合RTP标准）
		// 这样ffplay可以正确估计帧率，避免"not enough frames to estimate rate"错误
		current_timestamp = frame_timestamp;
		frame_timestamp += timestamp_increment;  // 每帧固定增量
		
		// 强制第一个帧为IDR帧（确保SPS/PPS被发送）
		if (frame_count == 0) {
			frame->pict_type = AV_PICTURE_TYPE_I;
			// 注意：key_frame 字段在新版 FFmpeg 中已弃用，设置 pict_type 即可
			std::cout << "[编码线程] 强制第一个帧为IDR帧（应包含SPS/PPS）" << std::endl;
		}
		
		// 编码帧
		int ret = avcodec_send_frame(codecCtx, frame);
		if (ret >= 0)
		{
			AVPacket* out_pkt = av_packet_alloc();
			
			// 接收所有可用的编码包
			while (avcodec_receive_packet(codecCtx, out_pkt) >= 0)
			{
				// 检查是否包含SPS/PPS（NAL类型7或8）
				bool has_sps_pps = false;
				int pos = 0;
				while (pos < out_pkt->size - 3) {
					// 查找起始码
					if (out_pkt->data[pos] == 0 && out_pkt->data[pos+1] == 0) {
						int start_code_len = 0;
						if (pos < out_pkt->size - 3 && out_pkt->data[pos+2] == 0 && out_pkt->data[pos+3] == 1) {
							start_code_len = 4;
						} else if (out_pkt->data[pos+2] == 1) {
							start_code_len = 3;
						}
						
						if (start_code_len > 0 && pos + start_code_len < out_pkt->size) {
							uint8_t nal_type = out_pkt->data[pos + start_code_len] & 0x1F;
							if (nal_type == 7 || nal_type == 8) {  // SPS or PPS
								has_sps_pps = true;
								break;
							}
						}
					}
					pos++;
				}
				
				// 通过RTP发送H.264数据
				send_h264_data(out_pkt->data, out_pkt->size);
				bytes_sent += out_pkt->size;
				
				// 检查是否为关键帧
				if (out_pkt->flags & AV_PKT_FLAG_KEY) {
					if (has_sps_pps) {
						std::cout << "[编码线程] ✓ IDR关键帧已发送（包含SPS/PPS）" << std::endl;
					} else {
						std::cerr << "[编码线程] ⚠ IDR关键帧已发送，但未检测到SPS/PPS！" << std::endl;
					}
				}
				
				av_packet_unref(out_pkt);
				frame_count++;
			}
			
			av_packet_free(&out_pkt);
		}
		
		// 释放帧
		av_frame_free(&frame);
		
		// 每5秒报告一次
		auto now = std::chrono::steady_clock::now();
		if (std::chrono::duration_cast<std::chrono::seconds>(now - last_report).count() >= 5)
		{
			double mbytes = bytes_sent / (1024.0 * 1024.0);
			std::cout << "[编码] 已编码 " << frame_count << " 帧, 已发送 " 
				      << std::fixed << std::setprecision(2) << mbytes << " MB, 队列大小: " 
				      << frame_queue.size() << std::endl;
			last_report = now;
		}
	}
	
	// 刷新编码器
	avcodec_send_frame(codecCtx, nullptr);
	AVPacket* out_pkt = av_packet_alloc();
	while (avcodec_receive_packet(codecCtx, out_pkt) >= 0)
	{
		send_h264_data(out_pkt->data, out_pkt->size);
		bytes_sent += out_pkt->size;
		av_packet_unref(out_pkt);
		frame_count++;
	}
	av_packet_free(&out_pkt);
	
	double mbytes = bytes_sent / (1024.0 * 1024.0);
	std::cout << "[编码线程] 推流结束，共编码 " << frame_count << " 帧，发送 " 
		      << std::fixed << std::setprecision(2) << mbytes << " MB" << std::endl;
}
