#include"video.h"
#include<chrono>
#include<iomanip>
#include<vector>
#include<regex>
#include<set>
#include<numeric> // for accumulate
#include<cmath>   // for abs

extern "C" {
#include <libavutil/imgutils.h>  // for av_image_fill_arrays
}

#ifdef _WIN32
#include <dshow.h>
#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

// 摄像头支持的视频格式
struct VideoCapability {
    int width;
    int height;
    int fps;           // 最大帧率
    std::string format; // 像素格式名称 (YUY2, NV12, MJPG等)
    GUID mediaSubtype; // DirectShow 媒体子类型
};

// 查询摄像头支持的所有视频格式
std::vector<VideoCapability> query_camera_capabilities(const std::string& device_name) {
    std::vector<VideoCapability> caps;
    
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool need_uninit = SUCCEEDED(hr);
    
    ICreateDevEnum* pDevEnum = nullptr;
    hr = CoCreateInstance(CLSID_SystemDeviceEnum, NULL, CLSCTX_INPROC_SERVER,
                          IID_ICreateDevEnum, (void**)&pDevEnum);
    
    if (FAILED(hr)) {
        if (need_uninit) CoUninitialize();
        return caps;
    }
    
    IEnumMoniker* pEnum = nullptr;
    hr = pDevEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &pEnum, 0);
    
    if (hr != S_OK || !pEnum) {
        pDevEnum->Release();
        if (need_uninit) CoUninitialize();
        return caps;
    }
    
    IMoniker* pMoniker = nullptr;
    while (pEnum->Next(1, &pMoniker, NULL) == S_OK) {
        IPropertyBag* pPropBag = nullptr;
        hr = pMoniker->BindToStorage(0, 0, IID_IPropertyBag, (void**)&pPropBag);
        
        if (SUCCEEDED(hr)) {
            VARIANT var;
            VariantInit(&var);
            hr = pPropBag->Read(L"FriendlyName", &var, 0);
            
            if (SUCCEEDED(hr)) {
                // 转换设备名
                int len = WideCharToMultiByte(CP_UTF8, 0, var.bstrVal, -1, NULL, 0, NULL, NULL);
                std::string name(len - 1, 0);
                WideCharToMultiByte(CP_UTF8, 0, var.bstrVal, -1, &name[0], len, NULL, NULL);
                VariantClear(&var);
                
                // 找到目标设备
                if (name == device_name) {
                    // 绑定到设备获取 IBaseFilter
                    IBaseFilter* pFilter = nullptr;
                    hr = pMoniker->BindToObject(0, 0, IID_IBaseFilter, (void**)&pFilter);
                    
                    if (SUCCEEDED(hr)) {
                        // 枚举输出引脚
                        IEnumPins* pEnumPins = nullptr;
                        hr = pFilter->EnumPins(&pEnumPins);
                        
                        if (SUCCEEDED(hr)) {
                            IPin* pPin = nullptr;
                            while (pEnumPins->Next(1, &pPin, NULL) == S_OK) {
                                PIN_DIRECTION dir;
                                pPin->QueryDirection(&dir);
                                
                                if (dir == PINDIR_OUTPUT) {
                                    // 获取 IAMStreamConfig 接口
                                    IAMStreamConfig* pConfig = nullptr;
                                    hr = pPin->QueryInterface(IID_IAMStreamConfig, (void**)&pConfig);
                                    
                                    if (SUCCEEDED(hr)) {
                                        int count = 0, size = 0;
                                        hr = pConfig->GetNumberOfCapabilities(&count, &size);
                                        
                                        if (SUCCEEDED(hr) && size == sizeof(VIDEO_STREAM_CONFIG_CAPS)) {
                                            for (int i = 0; i < count; i++) {
                                                AM_MEDIA_TYPE* pmt = nullptr;
                                                VIDEO_STREAM_CONFIG_CAPS scc;
                                                
                                                hr = pConfig->GetStreamCaps(i, &pmt, (BYTE*)&scc);
                                                if (SUCCEEDED(hr) && pmt) {
                                                    if (pmt->formattype == FORMAT_VideoInfo && pmt->cbFormat >= sizeof(VIDEOINFOHEADER)) {
                                                        VIDEOINFOHEADER* pVih = (VIDEOINFOHEADER*)pmt->pbFormat;
                                                        
                                                        VideoCapability cap;
                                                        cap.width = pVih->bmiHeader.biWidth;
                                                        cap.height = abs(pVih->bmiHeader.biHeight);
                                                        cap.fps = (pVih->AvgTimePerFrame > 0) ? (int)(10000000LL / pVih->AvgTimePerFrame) : 30;
                                                        cap.mediaSubtype = pmt->subtype;
                                                        
                                                        // 识别格式名称
                                                        if (pmt->subtype == MEDIASUBTYPE_YUY2) cap.format = "yuyv422";
                                                        else if (pmt->subtype == MEDIASUBTYPE_NV12) cap.format = "nv12";
                                                        else if (pmt->subtype == MEDIASUBTYPE_MJPG) cap.format = "mjpeg";
                                                        else if (pmt->subtype == MEDIASUBTYPE_RGB24) cap.format = "bgr24";
                                                        else cap.format = "unknown";
                                                        
                                                        caps.push_back(cap);
                                                    }
                                                    
                                                    if (pmt->cbFormat) CoTaskMemFree(pmt->pbFormat);
                                                    if (pmt->pUnk) pmt->pUnk->Release();
                                                    CoTaskMemFree(pmt);
                                                }
                                            }
                                        }
                                        pConfig->Release();
                                    }
                                }
                                pPin->Release();
                            }
                            pEnumPins->Release();
                        }
                        pFilter->Release();
                    }
                    pPropBag->Release();
                    pMoniker->Release();
                    break; // 找到目标设备，退出循环
                }
            }
            pPropBag->Release();
        }
        pMoniker->Release();
    }
    
    pEnum->Release();
    pDevEnum->Release();
    if (need_uninit) CoUninitialize();
    
    return caps;
}

// 从能力列表中选择最佳配置（最接近目标分辨率）
VideoCapability select_best_capability(const std::vector<VideoCapability>& caps, int target_w, int target_h, int target_fps) {
    VideoCapability best = {640, 480, 30, "yuyv422", MEDIASUBTYPE_YUY2}; // 默认值
    int best_score = -1;
    
    for (const auto& cap : caps) {
        // 跳过 MJPEG（需要解码，延迟高）
        if (cap.format == "mjpeg") continue;
        
        // 计算分数：分辨率越接近目标越好，优先选择 >= 目标的
        int w_diff = cap.width - target_w;
        int h_diff = cap.height - target_h;
        
        // 分辨率匹配度（负分表示小于目标，正分表示大于等于目标）
        int res_score = 0;
        if (cap.width >= target_w && cap.height >= target_h) {
            // 大于等于目标：越接近越好
            res_score = 10000 - (w_diff + h_diff);
        } else {
            // 小于目标：按比例给分
            res_score = (cap.width * cap.height * 100) / (target_w * target_h);
        }
        
        // 帧率匹配度
        int fps_score = (cap.fps >= target_fps) ? 1000 : cap.fps * 10;
        
        // 格式优先级：nv12 > yuyv422 > 其他
        int fmt_score = 0;
        if (cap.format == "nv12") fmt_score = 200;
        else if (cap.format == "yuyv422") fmt_score = 100;
        
        int total_score = res_score + fps_score + fmt_score;
        
        if (total_score > best_score) {
            best_score = total_score;
            best = cap;
        }
    }
    
    return best;
}

// 使用 DirectShow 枚举视频设备（这是 Windows 标准方式）
std::vector<std::string> enumerate_video_devices() {
    std::vector<std::string> devices;
    
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool need_uninit = SUCCEEDED(hr);
    
    ICreateDevEnum* pDevEnum = nullptr;
    hr = CoCreateInstance(CLSID_SystemDeviceEnum, NULL, CLSCTX_INPROC_SERVER,
                          IID_ICreateDevEnum, (void**)&pDevEnum);
    
    if (SUCCEEDED(hr)) {
        IEnumMoniker* pEnum = nullptr;
        hr = pDevEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &pEnum, 0);
        
        if (hr == S_OK && pEnum) {
            IMoniker* pMoniker = nullptr;
            while (pEnum->Next(1, &pMoniker, NULL) == S_OK) {
                IPropertyBag* pPropBag = nullptr;
                hr = pMoniker->BindToStorage(0, 0, IID_IPropertyBag, (void**)&pPropBag);
                
                if (SUCCEEDED(hr)) {
                    VARIANT var;
                    VariantInit(&var);
                    hr = pPropBag->Read(L"FriendlyName", &var, 0);
                    
                    if (SUCCEEDED(hr)) {
                        // 转换宽字符到 UTF-8
                        int len = WideCharToMultiByte(CP_UTF8, 0, var.bstrVal, -1, NULL, 0, NULL, NULL);
                        std::string name(len - 1, 0);
                        WideCharToMultiByte(CP_UTF8, 0, var.bstrVal, -1, &name[0], len, NULL, NULL);
                        devices.push_back(name);
                        VariantClear(&var);
                    }
                    pPropBag->Release();
                }
                pMoniker->Release();
            }
            pEnum->Release();
        }
        pDevEnum->Release();
    }
    
    if (need_uninit) {
        CoUninitialize();
    }
    
    return devices;
}

std::string get_first_video_device() {
    auto devices = enumerate_video_devices();
    if (devices.empty()) {
        return "";
    }
    return devices[0];
}

#else
// Linux/Mac: 使用 v4l2 或其他方式
std::vector<std::string> enumerate_video_devices() {
    return {"/dev/video0"};
}

std::string get_first_video_device() {
    return "/dev/video0";
}
#endif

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

	// 预分配RTP负载缓冲区，避免运行时内存分配
	mFuPayload.reserve(1500);  // MTU大小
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
	//获取编码器 - 优先使用硬件编码，通过实际打开测试可用性
	const AVCodec* codec = nullptr;
	bool use_hw = false;
	
	// 尝试硬件编码器（按优先级：NVENC > AMF > QSV）
	const char* hw_encoders[] = {"h264_nvenc", "h264_amf", "h264_qsv", nullptr};
	const char* hw_names[] = {"NVIDIA NVENC", "AMD AMF", "Intel QSV"};
	
	for (int i = 0; hw_encoders[i] != nullptr; i++) {
		const AVCodec* test_codec = avcodec_find_encoder_by_name(hw_encoders[i]);
		if (!test_codec) continue;
		
		// 尝试打开编码器来验证硬件是否真的可用
		AVCodecContext* test_ctx = avcodec_alloc_context3(test_codec);
		if (!test_ctx) continue;
		
		test_ctx->width = width;
		test_ctx->height = height;
		test_ctx->time_base = {1, fps};
		test_ctx->framerate = {fps, 1};
		test_ctx->pix_fmt = AV_PIX_FMT_YUV420P;
		test_ctx->gop_size = 30;
		test_ctx->max_b_frames = 0;
		
		int ret = avcodec_open2(test_ctx, test_codec, nullptr);
		avcodec_free_context(&test_ctx);
		
		if (ret >= 0) {
			// 硬件编码器可用
			codec = test_codec;
			std::cout << "[编码器] 使用 " << hw_names[i] << " 硬件编码" << std::endl;
			use_hw = true;
			break;
		} else {
			std::cout << "[编码器] " << hw_names[i] << " 不可用，尝试下一个..." << std::endl;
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
	codecCtx->gop_size = 30;  // 30帧一个GOP（约3秒@10fps），减少IDR开销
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
			av_dict_set(&codec_options, "usage", "lowlatency", 0);       // 低延迟模式
			av_dict_set(&codec_options, "quality", "speed", 0);          // 速度优先
			av_dict_set(&codec_options, "rc", "cbr", 0);                 // CBR 码率控制
			av_dict_set(&codec_options, "b", "2M", 0);                   // 目标码率 2Mbps
			av_dict_set(&codec_options, "maxrate", "2M", 0);             // 最大码率限制
			av_dict_set(&codec_options, "bufsize", "4M", 0);             // 缓冲区大小
			av_dict_set(&codec_options, "rc_lookahead", "0", 0);         // 禁用前瞻
			av_dict_set(&codec_options, "header_insertion_mode", "idr", 0);
			av_dict_set(&codec_options, "forced_idr", "1", 0);           // 强制IDR帧
			av_dict_set(&codec_options, "filler_data", "0", 0);          // 禁用填充数据
			av_dict_set(&codec_options, "vbaq", "0", 0);                 // 禁用VBAQ（加速）
			av_dict_set(&codec_options, "preanalysis", "0", 0);          // 禁用预分析（加速）
			std::cout << "[AMF编码器] GOP=" << codecCtx->gop_size << ", CBR=2Mbps, 低延迟模式" << std::endl;
		}
		else if (strcmp(codec_name, "h264_qsv") == 0) {
			// Intel QSV 参数 - 优化实时流
			av_dict_set(&codec_options, "preset", "veryfast", 0);     // 最快预设
			av_dict_set(&codec_options, "look_ahead", "0", 0);        // 禁用前瞻
			av_dict_set(&codec_options, "look_ahead_depth", "0", 0);  // 前瞻深度0
			av_dict_set(&codec_options, "b", "2M", 0);                // 目标码率 2Mbps
			av_dict_set(&codec_options, "maxrate", "2M", 0);          // 最大码率
			av_dict_set(&codec_options, "bufsize", "4M", 0);          // 缓冲区
			av_dict_set(&codec_options, "repeat_pps", "1", 0);        // 重复PPS
			av_dict_set(&codec_options, "low_delay_brc", "1", 0);     // 低延迟码率控制
			av_dict_set(&codec_options, "async_depth", "1", 0);       // 最小异步深度
			std::cout << "[QSV编码器] GOP=" << codecCtx->gop_size << ", 2Mbps, 低延迟模式" << std::endl;
		}
		else if (strcmp(codec_name, "h264_nvenc") == 0) {
			// NVIDIA NVENC 参数 - 优化实时流，与AMF对齐
			av_dict_set(&codec_options, "preset", "p1", 0);           // 最快预设 (p1=fastest)
			av_dict_set(&codec_options, "tune", "ull", 0);            // Ultra Low Latency
			av_dict_set(&codec_options, "rc", "cbr", 0);              // CBR 码率控制，避免缓冲区溢出
			av_dict_set(&codec_options, "cbr", "1", 0);               // 强制 CBR
			av_dict_set(&codec_options, "b", "2M", 0);                // 目标码率 2Mbps
			av_dict_set(&codec_options, "maxrate", "2M", 0);          // 最大码率限制
			av_dict_set(&codec_options, "bufsize", "4M", 0);          // 缓冲区大小 (2倍码率)
			av_dict_set(&codec_options, "delay", "0", 0);             // 零延迟
			av_dict_set(&codec_options, "zerolatency", "1", 0);       // 零延迟模式
			av_dict_set(&codec_options, "rc-lookahead", "0", 0);      // 禁用前瞻
			av_dict_set(&codec_options, "no-scenecut", "1", 0);       // 禁用场景切换检测
			av_dict_set(&codec_options, "forced-idr", "1", 0);        // 强制IDR帧
			av_dict_set(&codec_options, "strict_gop", "1", 0);        // 严格GOP
			av_dict_set(&codec_options, "b_adapt", "0", 0);           // 禁用B帧自适应
			av_dict_set(&codec_options, "spatial-aq", "0", 0);        // 禁用空间AQ（加速）
			av_dict_set(&codec_options, "temporal-aq", "0", 0);       // 禁用时间AQ（加速）
			std::cout << "[NVENC编码器] GOP=" << codecCtx->gop_size << ", CBR=2Mbps, ULL模式" << std::endl;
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

	const AVInputFormat* input_fmt = av_find_input_format("dshow");
	if (!input_fmt) throw std::runtime_error("输入格式未找到...\n");

	// 自动检测摄像头设备
	std::string actual_device = device_name;
	if (actual_device.empty()) {
		std::cout << "[设备] 正在检测可用摄像头..." << std::endl;
		auto devices = enumerate_video_devices();
		
		if (devices.empty()) {
			throw std::runtime_error("未检测到任何摄像头设备！请确认摄像头已连接。");
		}
		
		std::cout << "[设备] 检测到 " << devices.size() << " 个摄像头:" << std::endl;
		for (size_t i = 0; i < devices.size(); i++) {
			std::cout << "  [" << i << "] " << devices[i] << std::endl;
		}
		
		actual_device = devices[0];
		std::cout << "[设备] 自动选择: " << actual_device << std::endl;
	}

	// 构造 dshow 输入 URL
	std::string input_url = "video=" + actual_device;

#ifdef _WIN32
	// 查询摄像头支持的能力
	std::cout << "[设备] 正在查询摄像头能力..." << std::endl;
	auto caps = query_camera_capabilities(actual_device);
	
	int selected_w = width, selected_h = height, selected_fps = fps;
	std::string selected_fmt;
	
	if (!caps.empty()) {
		// 打印摄像头支持的格式（去重显示）
		std::cout << "[设备] 摄像头支持的格式:" << std::endl;
		std::set<std::string> shown;
		for (const auto& cap : caps) {
			std::string key = std::to_string(cap.width) + "x" + std::to_string(cap.height) 
			                + "@" + std::to_string(cap.fps) + "fps " + cap.format;
			if (shown.find(key) == shown.end()) {
				std::cout << "  " << key << std::endl;
				shown.insert(key);
			}
		}
		
		// 智能选择最佳配置
		auto best = select_best_capability(caps, width, height, fps);
		selected_w = best.width;
		selected_h = best.height;
		selected_fps = best.fps;
		selected_fmt = best.format;
		
		std::cout << "[设备] 智能选择: " << selected_w << "x" << selected_h 
		          << "@" << selected_fps << "fps " << selected_fmt << std::endl;
	} else {
		std::cout << "[设备] 无法查询能力，使用默认参数" << std::endl;
	}
	
	// 使用选定的参数打开摄像头
	AVDictionary* options = nullptr;
	av_dict_set(&options, "video_size", (std::to_string(selected_w) + "x" + std::to_string(selected_h)).c_str(), 0);
	av_dict_set(&options, "framerate", std::to_string(selected_fps).c_str(), 0);
	if (!selected_fmt.empty()) {
		av_dict_set(&options, "pixel_format", selected_fmt.c_str(), 0);
	}
	av_dict_set(&options, "rtbufsize", "16777216", 0);
	av_dict_set(&options, "fflags", "nobuffer", 0);
	av_dict_set(&options, "analyzeduration", "0", 0);
	av_dict_set(&options, "probesize", "32768", 0);
	
	int ret = avformat_open_input(&fmtctx_input, input_url.c_str(), input_fmt, &options);
	av_dict_free(&options);
	
	if (ret >= 0) {
		// 更新实际使用的参数
		if (selected_w != width || selected_h != height) {
			std::cout << "[设备] 分辨率调整: " << width << "x" << height 
			          << " -> " << selected_w << "x" << selected_h << std::endl;
			width = selected_w;
			height = selected_h;
		}
		if (selected_fps != fps) {
			std::cout << "[设备] 帧率调整: " << fps << " -> " << selected_fps << std::endl;
			fps = selected_fps;
		}
	}
#else
	// 非 Windows 平台：直接尝试打开
	AVDictionary* options = nullptr;
	av_dict_set(&options, "video_size", (std::to_string(width) + "x" + std::to_string(height)).c_str(), 0);
	av_dict_set(&options, "framerate", std::to_string(fps).c_str(), 0);
	av_dict_set(&options, "rtbufsize", "16777216", 0);
	int ret = avformat_open_input(&fmtctx_input, input_url.c_str(), input_fmt, &options);
	av_dict_free(&options);
#endif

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

// RTP 头部结构（标准12字节）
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
	
	// 填充RTP头部（标准格式，无扩展头 X=0）
	rtp_header->vpxcc = 0x80;  // V=2, P=0, X=0, CC=0
	rtp_header->mpt = (marker ? 0x80 : 0x00) | 96;  // M=marker, PT=96 (H.264)
	rtp_header->seq = htons(seq_num);
	rtp_header->timestamp = htonl(current_timestamp);
	rtp_header->ssrc = htonl(ssrc);
	
	// 复制H.264 payload
	memcpy(rtp_packet + 12, payload, payload_size);
	
	// 发送RTP包（12字节RTP头 + payload）
	int total_size = 12 + payload_size;
	int sent = sendto(udp_socket, (const char*)rtp_packet, total_size, 0,
		(struct sockaddr*)&server_addr, sizeof(server_addr));
	
	if (sent < 0) {
		std::cerr << "[RTP] 发送失败" << std::endl;
	} else {
		packet_count++;
		
		// 每10秒打印一次RTP包详细信息（只打印FU-A大包，更有代表性）
		auto now = std::chrono::steady_clock::now();
		auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_debug_time).count();
		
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
		
		// 只在时间到了且是FU-A大包时打印（避免总是打印小包）
		if (elapsed >= 10 && nal_type == 28) {
			std::cout << "\n[RTP检测] ========================================" << std::endl;
			std::cout << "[RTP] 协议版本: " << ((rtp_header->vpxcc >> 6) & 0x03) << " (固定为2)" << std::endl;
			std::cout << "[RTP] 填充位P: " << ((rtp_header->vpxcc >> 5) & 0x01) << " (0=无填充)" << std::endl;
			std::cout << "[RTP] 扩展位X: " << ((rtp_header->vpxcc >> 4) & 0x01) << " (0=无扩展头)" << std::endl;
			std::cout << "[RTP] CSRC计数: " << (rtp_header->vpxcc & 0x0F) << std::endl;
			std::cout << "[RTP] Marker位: " << (marker ? "1 (帧结束)" : "0 (帧未结束)") << std::endl;
			std::cout << "[RTP] 载荷类型: " << (rtp_header->mpt & 0x7F) << " (96=H.264动态类型)" << std::endl;
			std::cout << "[RTP] 序列号: " << seq_num << " (每包+1，用于检测丢包)" << std::endl;
			std::cout << "[RTP] 时间戳: " << current_timestamp << " (90kHz时钟，基于实际时间)" << std::endl;
			std::cout << "[RTP] SSRC: 0x" << std::hex << ssrc << std::dec << " (同步源标识)" << std::endl;
			std::cout << "[RTP] -----------------------------------------" << std::endl;
			std::cout << "[RTP] H.264载荷: " << payload_size << " 字节" << std::endl;
			std::cout << "[RTP] RTP总大小: " << total_size << " 字节 (RTP头12 + H.264载荷" << payload_size << ")" << std::endl;
			std::cout << "[RTP] H.264内容: " << nal_desc << std::endl;
			std::cout << "[RTP] 已发送包数: " << packet_count << std::endl;
			std::cout << "[RTP检测] ========================================\n" << std::endl;
			
			last_debug_time = now;
		}
	}
	
	seq_num++;
}

// 获取NTP时间戳（64位）用于SEI
static uint64_t get_ntp_timestamp() {
	auto now = std::chrono::system_clock::now();
	auto duration = now.time_since_epoch();
	const uint64_t NTP_UNIX_OFFSET = 2208988800ULL;
	auto secs = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
	auto usecs = std::chrono::duration_cast<std::chrono::microseconds>(duration).count() % 1000000;
	uint32_t ntp_msw = (uint32_t)(secs + NTP_UNIX_OFFSET);
	uint32_t ntp_lsw = (uint32_t)((usecs * 4294967296ULL) / 1000000);
	return ((uint64_t)ntp_msw << 32) | ntp_lsw;
}

// 自定义UUID用于标识我们的SEI时间戳数据
// UUID: "LATENCY_TS_UUID!" (16字节)
static const uint8_t SEI_UUID[16] = {
	'L', 'A', 'T', 'E', 'N', 'C', 'Y', '_',
	'T', 'S', '_', 'U', 'U', 'I', 'D', '!'
};

void Recorder::send_h264_data(uint8_t* data, int size)
{
	// 处理可能包含多个NAL单元的编码包
	// FFmpeg编码器输出的包格式：起始码(3或4字节) + NAL单元数据 + 起始码 + NAL单元数据 + ...
	constexpr int MAX_RTP_PAYLOAD = 1400; // MTU - IP头 - UDP头 - RTP头
	int pos = 0;
	
	// 构建SEI NAL单元（user_data_unregistered类型）
	// 格式: [NAL头 0x06] [payload_type=5] [payload_size=24] [UUID 16字节] [NTP时间戳 8字节]
	// 使用采集时间戳（current_capture_ntp）而不是当前时间
	auto build_sei_nal = [this](uint8_t* buf) -> int {
		uint64_t ntp = current_capture_ntp;  // 使用采集时的时间戳
		int idx = 0;
		buf[idx++] = 0x06;  // NAL type = 6 (SEI)
		buf[idx++] = 5;     // payload_type = 5 (user_data_unregistered)
		buf[idx++] = 24;    // payload_size = 16 (UUID) + 8 (NTP timestamp)
		memcpy(buf + idx, SEI_UUID, 16);
		idx += 16;
		// NTP时间戳（大端序）
		for (int i = 7; i >= 0; i--) {
			buf[idx++] = (ntp >> (i * 8)) & 0xFF;
		}
		buf[idx++] = 0x80;  // RBSP trailing bits
		return idx;  // 总共28字节
	};
	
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
			uint8_t fu_indicator = (nal_header & 0xE0) | 28; //保留原始NAL头的F和NRI位同时设置type为28
			uint8_t fu_header = nal_type;
			
			int frag_offset = 1; // 跳过原始NAL头
			bool first_fragment = true;
			
			while (frag_offset < nal_size) {
				int fragment_size = (nal_size - frag_offset > MAX_RTP_PAYLOAD - 2) ? 
					(MAX_RTP_PAYLOAD - 2) : (nal_size - frag_offset);
				
				bool last_fragment = (frag_offset + fragment_size >= nal_size);
				
				// 复用预分配的FU-A负载缓冲区
				if (mFuPayload.size() < MAX_RTP_PAYLOAD) {
					mFuPayload.resize(MAX_RTP_PAYLOAD);
				}
				mFuPayload[0] = fu_indicator;
				mFuPayload[1] = fu_header;
				
				// 设置S和E位
				if (first_fragment) {
					mFuPayload[1] |= 0x80; // S bit
					first_fragment = false;
				}
				if (last_fragment) {
					mFuPayload[1] |= 0x40; // E bit
				}
				
				// 复制数据
				memcpy(mFuPayload.data() + 2, nal_data + frag_offset, fragment_size);
				
				// 发送RTP包：只有最后一个分片设置marker位
				send_rtp_packet(mFuPayload.data(), fragment_size + 2, last_fragment);
				
				frag_offset += fragment_size;
			}
		}
	};
	
	// 查找并处理所有NAL单元
	bool sei_sent_for_this_frame = false;  // 每帧只发送一次SEI
	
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
			uint8_t nal_type = data[nal_start] & 0x1F;
			
			// 在IDR帧(5)或P帧(1)之前插入SEI（每帧一次）
			if (!sei_sent_for_this_frame && (nal_type == 5 || nal_type == 1)) {
				uint8_t sei_buf[32];
				int sei_size = build_sei_nal(sei_buf);
				send_single_nal(sei_buf, sei_size);
				sei_sent_for_this_frame = true;
			}
			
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
	
	// 检查是否为原始格式（无需解码）
	AVCodecParameters* codecpar = fmtctx_input->streams[input_index]->codecpar;
	bool is_raw_format = (codecpar->format == AV_PIX_FMT_NV12 || 
	                      codecpar->format == AV_PIX_FMT_YUV420P ||
	                      codecpar->format == AV_PIX_FMT_YUYV422 ||
	                      codecpar->format == AV_PIX_FMT_UYVY422);
	
	if (is_raw_format) {
		std::cout << "[采集线程] 检测到原始格式(" << codecpar->format << ")，跳过解码步骤" << std::endl;
	}
	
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
			bool frame_ready = false;
			
			if (is_raw_format) {
				// 原始格式：直接从 packet 构建 AVFrame，跳过解码器
				input_frame->format = codecpar->format;
				input_frame->width = codecpar->width;
				input_frame->height = codecpar->height;
				
				// 直接映射 packet 数据到 frame（零拷贝）
				ret = av_image_fill_arrays(input_frame->data, input_frame->linesize,
					packet->data, (AVPixelFormat)codecpar->format,
					codecpar->width, codecpar->height, 1);
				frame_ready = (ret > 0);
			} else {
				// 压缩格式（如MJPEG）：需要解码
				ret = avcodec_send_packet(dec_ctx, packet);
				if (ret >= 0) {
					ret = avcodec_receive_frame(dec_ctx, input_frame);
					frame_ready = (ret == 0);
				}
			}
			
			if (frame_ready)
			{
				// 记录第一帧时间
				auto frame_time = std::chrono::steady_clock::now();
				if (first_frame) {
					std::cout << "[采集] 摄像头输出格式: " << input_frame->format 
					          << (is_raw_format ? " (nv12是原始像素格式，无需解码)" : " (需要解码)") << std::endl;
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
					
					// 放入队列供编码线程处理（带采集时间戳）
					uint64_t capture_ntp = get_ntp_timestamp();
					
					// 获取当前时间
					auto now = std::chrono::steady_clock::now();
					
					// ============ 简单运动检测 (SAD) ============
					// 使用Y平面计算SAD
					int y_size = output_frame->width * output_frame->height;
					
					// 确保上一帧缓冲区大小正确
					if (prev_y_plane.size() != y_size) {
						prev_y_plane.resize(y_size);
						// 第一帧，直接复制，不计算
						memcpy(prev_y_plane.data(), output_frame->data[0], y_size);
					} else {
						// 计算SAD
						double sad_avg = CalculateSAD(output_frame->data[0], prev_y_plane.data(), output_frame->width, output_frame->height);
						
						// 更新上一帧
						memcpy(prev_y_plane.data(), output_frame->data[0], y_size);
						
						// 根据SAD调整码率
						// SAD < 2: 静止
						// SAD 2-10: 低运动
						// SAD > 10: 高运动
						int motion_level = 0;
						if (sad_avg > 10.0) motion_level = 2; // High
						else if (sad_avg > 2.0) motion_level = 1; // Low
						else motion_level = 0; // Static
						
						UpdateBitrate(motion_level);
						
						// 每秒打印一次检测结果
						static auto last_print = now;
						if (std::chrono::duration_cast<std::chrono::seconds>(now - last_print).count() >= 1) {
							std::cout << "[运动检测] SAD: " << std::fixed << std::setprecision(2) << sad_avg 
							          << ", 级别: " << (motion_level == 2 ? "High" : (motion_level == 1 ? "Low" : "Static"))
									  << ", 目标码率: " << current_bitrate_kbps_ << " kbps" << std::endl;
							last_print = now;
						}
					}
					// ==========================================

					frame_queue.push(output_frame, capture_ntp);
					frame_count++;
					
					// 每5秒报告一次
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
	int64_t idr_count = 0;  // IDR帧计数
	auto last_report = std::chrono::steady_clock::now();
	
	// 记录编码开始时间（用于RTP时间戳计算）
	encode_start_time = std::chrono::steady_clock::now();
	auto timestamp_start = std::chrono::steady_clock::now();
	
	// RTP时间戳：基于实际时间（90kHz时钟）
	// 这样时间戳能准确反映实际帧间隔，避免播放器因时间戳与实际不符而卡顿
	std::cout << "[编码线程] 开始编码并推流..." << std::endl;
	std::cout << "[编码线程] 目标帧率: " << fps << " fps, 时间戳基于实际时间(90kHz)" << std::endl;

	while (is_running.load() || frame_queue.size() > 0)
	{
		// 从队列获取帧（带采集时间戳）
		TimestampedFrame tf = frame_queue.pop_with_timestamp(100);
		if (!tf.frame) continue;
		
		AVFrame* frame = tf.frame;
		current_capture_ntp = tf.capture_ntp;  // 保存采集时间戳供SEI使用

		// 更新RTP时间戳：基于实际时间（90kHz时钟）
		// elapsed_ms * 90 = elapsed_ms * 90000 / 1000
		auto now = std::chrono::steady_clock::now();
		auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - timestamp_start).count();
		current_timestamp = (uint32_t)(elapsed_ms * 90);  // 90kHz 时钟
		
		// 设置帧类型提示（主要对软件编码器有效，AMF 通过编码器参数控制）
		int gop_size = codecCtx->gop_size > 0 ? codecCtx->gop_size : 10;
		if (frame_count % gop_size == 0) {
			frame->pict_type = AV_PICTURE_TYPE_I;
			frame->flags |= AV_FRAME_FLAG_KEY;
		} else {
			frame->pict_type = AV_PICTURE_TYPE_NONE;
		}
		
		// 编码帧
		int ret = avcodec_send_frame(codecCtx, frame);
		if (ret >= 0)
		{
			AVPacket* out_pkt = av_packet_alloc();
			
			// 接收所有可用的编码包
			while (avcodec_receive_packet(codecCtx, out_pkt) >= 0)
			{
					// 通过RTP发送H.264数据
				send_h264_data(out_pkt->data, out_pkt->size);
				bytes_sent += out_pkt->size;
				
				// 检查是否为关键帧
				if (out_pkt->flags & AV_PKT_FLAG_KEY) {
					idr_count++;
				}
				
				av_packet_unref(out_pkt);
				frame_count++;
			}
			
			av_packet_free(&out_pkt);
		}
		
		// 释放帧
		av_frame_free(&frame);
		
		// 每5秒报告一次
		now = std::chrono::steady_clock::now();
		if (std::chrono::duration_cast<std::chrono::seconds>(now - last_report).count() >= 5)
		{
			double mbytes = bytes_sent / (1024.0 * 1024.0);
			std::cout << "[编码] 已编码 " << frame_count << " 帧, IDR: " << idr_count 
				      << ", 已发送 " << std::fixed << std::setprecision(2) << mbytes 
				      << " MB, 队列: " << frame_queue.size() << std::endl;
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

// ============ 运动检测与码率控制 ============

double Recorder::CalculateSAD(const uint8_t* current_y, const uint8_t* prev_y, int width, int height)
{
	if (!current_y || !prev_y) return 0.0;
	
	long long sum_diff = 0;
	int size = width * height;
	
	// 简单优化：每隔一个像素采样，减少计算量 (降采样 2x)
	// 或者直接计算所有像素
	for (int i = 0; i < size; i += 2) {
		sum_diff += std::abs(current_y[i] - prev_y[i]);
	}
	
	// 归一化 (注意采样了 1/2 的点)
	return (double)sum_diff / (size / 2);
}

void Recorder::UpdateBitrate(int motion_level)
{
	uint32_t target_kbps = 2000; // 默认
	
	switch (motion_level) {
		case 0: target_kbps = 500; break;  // Static
		case 1: target_kbps = 1200; break; // Low
		case 2: target_kbps = 3000; break; // High
	}
	
	uint32_t current = current_bitrate_kbps_.load();
	if (current != target_kbps) {
		current_bitrate_kbps_.store(target_kbps);
		
		if (codecCtx) {
			int64_t new_bitrate = target_kbps * 1000LL;
			
			// 通用设置
			codecCtx->bit_rate = new_bitrate;
			codecCtx->rc_min_rate = new_bitrate;
			codecCtx->rc_max_rate = new_bitrate;
			codecCtx->rc_buffer_size = (int)new_bitrate;
			
			// 尝试设置硬件编码器特定参数
			if (codecCtx->codec && codecCtx->priv_data) {
				const char* codec_name = codecCtx->codec->name;
				// 简单的字符串包含检查
				if (strstr(codec_name, "nvenc") || strstr(codec_name, "amf") || strstr(codec_name, "qsv")) {
					av_opt_set_int(codecCtx->priv_data, "b", new_bitrate, 0);
					av_opt_set_int(codecCtx->priv_data, "maxrate", new_bitrate, 0);
				}
			}
			
			std::cout << "[码率控制] 调整目标码率为 " << target_kbps << " kbps (SAD级别: " << motion_level << ")" << std::endl;
		}
	}
}
