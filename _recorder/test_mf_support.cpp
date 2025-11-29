// 临时测试：强制使用 h264_mf
#include <iostream>
extern "C" {
#include <libavcodec/avcodec.h>
}

int main() {
    const AVCodec* codec = avcodec_find_encoder_by_name("h264_mf");
    if (codec) {
        std::cout << " h264_mf 可用!" << std::endl;
        std::cout << "   名称: " << codec->name << std::endl;
        std::cout << "   描述: " << codec->long_name << std::endl;
    } else {
        std::cout << " h264_mf 不可用" << std::endl;
    }
    return 0;
}
