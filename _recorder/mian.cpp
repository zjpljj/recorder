#include "video.h"

int main(int argc, char* argv[])
{
    std::string server_ip = "127.0.0.1";  // RTSP服务器IP
    int server_port = 9000;                // UDP推流端口
    std::string device_name = "";          // 留空表示自动选择
    int width = 1280;                      // 使用硬件支持的分辨率
    int height = 720;
    int fps = 30;                          // 使用硬件支持的最高帧率
    int max_duration = 0;                  // 最大录制时长（秒），0表示无限制
    
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            server_ip = argv[i + 1];
            i++;
        }
        else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            server_port = std::stoi(argv[i + 1]);
            i++;
        }
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            device_name = argv[i + 1];
            i++;
        }
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) {
            width = std::stoi(argv[i + 1]);
            i++;
        }
        else if (strcmp(argv[i], "-h") == 0 && i + 1 < argc) {
            height = std::stoi(argv[i + 1]);
            i++;
        }
        else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            fps = std::stoi(argv[i + 1]);
            i++;
        }
        else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            max_duration = std::stoi(argv[i + 1]);
            i++;
        }
        else if (strcmp(argv[i], "--help") == 0) {
            std::cout << "用法: _recorder.exe [选项]" << std::endl;
            std::cout << "选项:" << std::endl;
            std::cout << "  -s <IP地址>  RTSP服务器IP地址 (默认: 127.0.0.1)" << std::endl;
            std::cout << "  -p <端口>    UDP推流端口 (默认: 9000)" << std::endl;
            std::cout << "  -d <设备>    摄像头设备名称 (默认: 自动选择)" << std::endl;
            std::cout << "  -w <宽度>    视频宽度 (默认: 1280)" << std::endl;
            std::cout << "  -h <高度>    视频高度 (默认: 720)" << std::endl;
            std::cout << "  -f <帧率>    视频帧率 (默认: 30)" << std::endl;
            std::cout << "  -t <秒数>    最大录制时长（秒），0表示无限制 (默认: 0)" << std::endl;
            std::cout << "  --help       显示此帮助信息" << std::endl;
            return 0;
        }
    }
    try {
        Recorder capture(server_ip, server_port, device_name, width, height, fps, max_duration);
        std::cout << "启动摄像头采集并推流到 " << server_ip << ":" << server_port << std::endl;
        std::cout << "设备: " << (device_name.empty() ? "auto" : device_name) 
                  << " | 分辨率: " << width << "x" << height << " @ " << fps << "fps";
        if (max_duration > 0) {
            std::cout << " | 时长: " << max_duration << "秒";
        }
        std::cout << std::endl;
        
        capture.start();
        
        if (max_duration > 0) {
            std::cout << "推流已开始，将在 " << max_duration << " 秒后自动停止..." << std::endl;
            // 不需要等待用户输入，采集线程会自动在超时后停止
        } else {
            std::cout << "推流已开始，按 Enter 键停止..." << std::endl;
            std::cin.get();
            std::cout << "\n正在停止推流..." << std::endl;
            capture.Stop();
        }
        
        std::cout << "[主线程] 开始等待线程完成..." << std::endl;
        capture.WaitForCompletion();
        std::cout << "[主线程] 线程已完成，开始清理资源..." << std::endl;
        capture.Clean_up();
        std::cout << "[主线程] 清理完成！推流已停止。" << std::endl;
    }
    catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        return 1;
    }

    return 0;
}
