#include"video.h"
#include<chrono>
Recorder::Recorder(std::string& _outpath,std::string& _device_name
	,int _width,int _height,int _fps, int _max_duration_sec)
{
	outpath = _outpath; device_name = _device_name;
	width = _width; height = _height; fps = _fps;
	max_duration_sec = _max_duration_sec;
}

Recorder::~Recorder()
{
	if (!is_cleaned.load()) {
		Stop();
		WaitForCompletion(); // 等待线程完成
		Clean_up();
	}
}

int Recorder::start()
{
	init_input();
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
	avformat_network_init();
	if (avformat_alloc_output_context2(&avformatCtx, NULL, "mp4", outpath.c_str()) < 0)
		throw std::runtime_error("申请输出上午文失败...\n");

	//创建视频流
	video_stream = avformat_new_stream(avformatCtx, NULL);
	if (!video_stream) throw std::runtime_error("创建视频流失败...\n");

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
		std::cout << "[编码器] ⚠️ 使用软件编码（性能较差）" << std::endl;
		use_hw = false;
	}
	
	codecCtx = avcodec_alloc_context3(codec);
	if (!codecCtx) throw std::runtime_error("编码器上下文申请失败...\n");

	//配置编码参数
	codecCtx->width = width;
	codecCtx->height = height;
	codecCtx->time_base = { 1,fps };
	codecCtx->framerate = { fps,1 };
	codecCtx->gop_size = fps;  // 1秒一个GOP
	codecCtx->max_b_frames = 0; // 禁用B帧减少延迟
	codecCtx->pix_fmt = AV_PIX_FMT_YUV420P;
	codecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;

	//根据编码器类型设置参数
	AVDictionary* codec_options = nullptr;
	
	if (use_hw) {
		const char* codec_name = codec->name;
		if (strcmp(codec_name, "h264_amf") == 0) {
			// AMD AMF 参数 - 优化质量
			av_dict_set(&codec_options, "usage", "transcoding", 0);
			av_dict_set(&codec_options, "quality", "balanced", 0);
			av_dict_set(&codec_options, "rc", "cqp", 0);
			av_dict_set(&codec_options, "qp_i", "18", 0);
			av_dict_set(&codec_options, "qp_p", "20", 0);
		}
		else if (strcmp(codec_name, "h264_qsv") == 0) {
			// Intel QSV 参数
			av_dict_set(&codec_options, "preset", "veryfast", 0);
			av_dict_set(&codec_options, "look_ahead", "0", 0);
		}
		else if (strcmp(codec_name, "h264_nvenc") == 0) {
			// NVIDIA NVENC 参数
			av_dict_set(&codec_options, "preset", "p1", 0);
			av_dict_set(&codec_options, "tune", "ull", 0);
			av_dict_set(&codec_options, "zerolatency", "1", 0);
		}
	}
	else {
		// 软件编码参数
		av_dict_set(&codec_options, "preset", "ultrafast", 0);
		av_dict_set(&codec_options, "crf", "28", 0);
		av_dict_set(&codec_options, "tune", "zerolatency", 0);
		av_dict_set(&codec_options, "threads", "2", 0);
		av_dict_set(&codec_options, "x264-params", "rc-lookahead=0:sync-lookahead=0:me=dia:subme=1:ref=1", 0);
	}
	
	//打开编码器
	if (avcodec_open2(codecCtx, codec, &codec_options) < 0)
		throw std::runtime_error("打开编码器失败...\n");
	av_dict_free(&codec_options);
	
	//配置视频流 - 使用avcodec_parameters_from_context复制所有参数
	if (avcodec_parameters_from_context(video_stream->codecpar, codecCtx) < 0)
		throw std::runtime_error("复制编码器参数到流失败...\n");
	
	video_stream->time_base = codecCtx->time_base;
	index = video_stream->index;

	//打开输出文件
	if (!(avformatCtx->oformat->flags & AVFMT_NOFILE))
	{
		if (avio_open(&avformatCtx->pb, outpath.c_str(), AVIO_FLAG_WRITE) < 0)
			throw std::runtime_error("输出文件打开失败...\n");
	}
	//写入文件头
	if (avformat_write_header(avformatCtx, NULL) < 0)
		throw std::runtime_error("文件头写入失败...\n");
	
	// 设置输出格式低延迟标志
	avformatCtx->flags |= AVFMT_FLAG_FLUSH_PACKETS;
	
	// 初始化缩放器（将在采集线程中使用）
	AVCodecParameters* pmts = fmtctx_input->streams[input_index]->codecpar;
	// 从 SWS_FAST_BILINEAR 改为 SWS_LANCZOS（更高质量）或 SWS_BICUBIC（平衡）
	swsctx = sws_getContext(pmts->width, pmts->height,(AVPixelFormat)pmts->format, width, height
		, codecCtx->pix_fmt, SWS_BICUBIC, nullptr, nullptr, nullptr);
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
	
	std::cout << "[初始化] 编码器初始化完成" << std::endl;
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
	for (int i = 0; i < fmtctx_input->nb_streams; ++i) {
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
	
	// 最后关闭输出文件（写入文件尾）
	if (avformatCtx)
	{
		// 写入文件尾（包含 moov atom）
		int ret = av_write_trailer(avformatCtx);
		if (ret < 0) {
			char errbuf[256];
			av_strerror(ret, errbuf, sizeof(errbuf));
			std::cerr << "[清理] 写入文件尾失败: " << errbuf << std::endl;
		} else {
			std::cout << "[清理] 文件尾写入完成" << std::endl;
		}
		
		// 关闭文件
		if (!(avformatCtx->oformat->flags & AVFMT_NOFILE))
		{
			avio_closep(&avformatCtx->pb);
		}
		
		avformat_free_context(avformatCtx);
		avformatCtx = nullptr;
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
	auto last_report = std::chrono::steady_clock::now();
	
	std::cout << "[编码线程] 开始编码..." << std::endl;

	while (is_running.load() || frame_queue.size() > 0)
	{
		// 从队列获取帧
		AVFrame* frame = frame_queue.pop(100);
		if (!frame) continue;

		// 编码帧
		int ret = avcodec_send_frame(codecCtx, frame);
		if (ret >= 0)
		{
			AVPacket* out_pkt = av_packet_alloc();
			
			// 接收所有可用的编码包
			while (avcodec_receive_packet(codecCtx, out_pkt) >= 0)
			{
				out_pkt->stream_index = index;
				av_packet_rescale_ts(out_pkt, codecCtx->time_base, video_stream->time_base);
				
				// 写入文件
				ret = av_interleaved_write_frame(avformatCtx, out_pkt);
				if (ret < 0)
				{
					char errbuf[256];
					av_strerror(ret, errbuf, sizeof(errbuf));
					std::cerr << "[编码] 写入失败: " << errbuf << std::endl;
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
			std::cout << "[编码] 已编码 " << frame_count << " 帧, 队列大小: " 
				      << frame_queue.size() << std::endl;
			last_report = now;
		}
	}
	
	// 刷新编码器
	avcodec_send_frame(codecCtx, nullptr);
	AVPacket* out_pkt = av_packet_alloc();
	while (avcodec_receive_packet(codecCtx, out_pkt) >= 0)
	{
		out_pkt->stream_index = index;
		av_packet_rescale_ts(out_pkt, codecCtx->time_base, video_stream->time_base);
		av_interleaved_write_frame(avformatCtx, out_pkt);
		av_packet_unref(out_pkt);
		frame_count++;
	}
	av_packet_free(&out_pkt);
	
	std::cout << "[编码线程] 编码结束，共编码 " << frame_count << " 帧" << std::endl;
}
