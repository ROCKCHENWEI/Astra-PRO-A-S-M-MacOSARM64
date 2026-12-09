/*
 * [INPUT]: astra.h ABI 与单调时钟驱动的两次 USB 枚举。
 * [OUTPUT]: 可在临时目录加载的采集替身，用于检验命令行重连。
 * [POS]: watch_cli.py 的测试输入。
 * [PROTOCOL]: Update this header on change, then check AGENTS.md
 */
#include "astra.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

using Clock = std::chrono::steady_clock;
const auto launched = Clock::now();
bool fail_all() { return std::getenv("ASTRA_MOCK_FAIL_ALL") != nullptr; }
auto elapsed() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-launched).count();
}
astra_device device_at_now() {
    astra_device usb{};
    std::strcpy(usb.port,elapsed()<2000 ? "1-1" : "4-3");
    usb.bus = elapsed()<2000 ? 1 : 4;
    usb.address = elapsed()<2000 ? 4 : 6;
    return usb;
}
bool present() { return fail_all() || elapsed()<1250 || elapsed()>=2000; }
struct astra_camera { unsigned number=0; unsigned bus=0; };
int astra_list(astra_device *out, size_t capacity,size_t *total) {
    *total=present() ? 1 : 0;
    if (capacity && *total) *out=device_at_now();
    return ASTRA_OK;
}
int astra_open(const char *,const char *,astra_camera **) { return ASTRA_ERROR; }
int astra_open_calibrated(const char *, const char *preferred, astra_device *usb, astra_camera **camera) {
    if (fail_all() || !present()) return ASTRA_ERROR;
    *usb=device_at_now();
    if (usb->bus==4 && (!preferred || std::strcmp(preferred,"1-1"))) return ASTRA_ERROR;
    *camera=new astra_camera{0,usb->bus};
    return ASTRA_OK;
}
int astra_start(astra_camera *) { return ASTRA_OK; }
int astra_stop(astra_camera *) { return ASTRA_OK; }
void astra_close(astra_camera *camera) { delete camera; }
const char *astra_error() { return "Test USB disconnect"; }
int astra_read(astra_camera *camera,uint16_t *pixels,size_t,astra_frame *frame,unsigned) {
    std::this_thread::sleep_for(std::chrono::milliseconds(33));
    if (camera->bus==1 && !present()) return ASTRA_ERROR;
    std::fill_n(pixels,ASTRA_PIXELS,800);
    frame->frame_number=++camera->number;
    return ASTRA_OK;
}
int astra_color_list(astra_color_device *,size_t,size_t *) { return ASTRA_ERROR; }
int astra_color_open(const char *,astra_color_camera **) { return ASTRA_ERROR; }
int astra_color_read(astra_color_camera *,uint8_t *,size_t,astra_color_frame *,unsigned) { return ASTRA_ERROR; }
void astra_color_close(astra_color_camera *) {}
const char *astra_color_error() { return "Test stub"; }
