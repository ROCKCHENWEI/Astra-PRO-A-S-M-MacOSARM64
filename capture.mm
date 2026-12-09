/*
 * [INPUT]: astra.h 帧接口、AVFoundation 外置相机和调用方采集参数。
 * [OUTPUT]: USB 枚举、自动重连状态、彩色短测、毫米深度录制及帧统计。
 * [POS]: 命令行采集入口。原始深度行列与 RGB 采集保持独立。
 * [PROTOCOL]: Update this header on change, then check AGENTS.md
 */
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include "astra.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
static volatile sig_atomic_t interrupted = 0;
static void interrupt(int) { interrupted = 1; }

static void checked(int status) {
    if (status != ASTRA_OK) throw std::runtime_error(astra_error());
}

static unsigned duration(const char *text) {
    unsigned result = 0;
    const char *end = text + std::strlen(text);
    auto parsed = std::from_chars(text, end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !result || result > 3600)
        throw std::runtime_error("Duration must be 1–3600 seconds");
    return result;
}

static void save_png(const fs::path& path, const std::vector<uint16_t>& pixels) {
    auto url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
    auto color = CGColorSpaceCreateDeviceGray();
    auto provider = CGDataProviderCreateWithData(nullptr,pixels.data(),pixels.size()*2,nullptr);
    auto image = CGImageCreate(ASTRA_WIDTH, ASTRA_HEIGHT, 16, 16, ASTRA_WIDTH*2, color,
        CGBitmapInfo(kCGImageAlphaNone | kCGBitmapByteOrder16Little),provider,nullptr,false,kCGRenderingIntentDefault);
    auto dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,CFSTR("public.png"),1,nullptr);
    bool ok = false;
    if (dest && image) { CGImageDestinationAddImage(dest,image,nullptr); ok = CGImageDestinationFinalize(dest); }
    if (dest) CFRelease(dest);
    if (image) CGImageRelease(image);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(color);
    if (!ok) throw std::runtime_error("Could not export depth PNG");
}

static std::vector<astra_device> list_devices() {
    size_t count = 0;
    checked(astra_list(nullptr,0,&count));
    std::vector<astra_device> devices(count);
    checked(astra_list(devices.data(),devices.size(),&count));
    devices.resize(std::min(count, devices.size()));
    return devices;
}

static int list() {
    const auto devices = list_devices();
    for (const auto& device : devices) {
        std::printf("%s\t%u/%u\t2bc5:0403\n",device.port,device.bus,device.address);
    }
    return devices.empty() ? 2 : 0;
}

static int depth(const char *port, const char *calibration, unsigned seconds, const char *output) {
    astra_camera *raw = nullptr;
    checked(astra_open(port,calibration,&raw));
    std::unique_ptr<astra_camera,decltype(&astra_close)> camera(raw,astra_close);
    std::ofstream recording, timestamps;
    if (output) {
        if (!fs::create_directory(output)) throw std::runtime_error("Output directory already exists");
        recording.open(fs::path(output)/"depth.u16le",std::ios::binary);
        timestamps.open(fs::path(output)/"timestamps.csv");
        if (!recording || !timestamps) throw std::runtime_error("Cannot create output files");
        timestamps << "frame,device_ticks,host_monotonic_ns,rejected_frames\n";
    }
    checked(astra_start(raw));
    const auto start = Clock::now(), end = start + std::chrono::seconds(seconds);
    std::vector<uint16_t> pixels(ASTRA_PIXELS);
    astra_frame frame{};
    uint64_t count = 0, frames_with_depth = 0, timeouts = 0;
    while (!interrupted && Clock::now() < end) {
        const int status = astra_read(raw,pixels.data(),pixels.size(),&frame,500);
        if (status == ASTRA_TIMEOUT) { ++timeouts; continue; }
        checked(status);
        ++count;
        frames_with_depth += std::any_of(pixels.begin(),pixels.end(),[](uint16_t depth){return depth!=0;});
        if (output) {
            recording.write(reinterpret_cast<const char*>(pixels.data()),pixels.size()*2);
            timestamps << frame.frame_number << ',' << frame.device_ticks << ',' << frame.host_monotonic_ns
                       << ',' << frame.rejected_frames << '\n';
            if (!recording || !timestamps) throw std::runtime_error("Cannot write recording");
        }
    }
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    checked(astra_stop(raw));
    std::vector<uint16_t> valid;
    for (uint16_t pixel : pixels) if (pixel) valid.push_back(pixel);
    if (!valid.empty()) std::nth_element(valid.begin(),valid.begin()+valid.size()/2,valid.end());
    const unsigned median = valid.empty() ? 0 : valid[valid.size()/2];
    if (count && output) {
        recording.close();
        timestamps.close();
        if (!recording || !timestamps) throw std::runtime_error("Cannot finish recording");
        save_png(fs::path(output)/"last-depth.png",pixels);
    }
    std::printf("port=%s frames=%llu with_depth=%llu timeouts=%llu rejected=%llu fps=%.2f last_valid=%zu last_median_mm=%u\n",
        port,(unsigned long long)count,(unsigned long long)frames_with_depth,(unsigned long long)timeouts,
        (unsigned long long)frame.rejected_frames,count/elapsed,valid.size(),median);
    if (interrupted) return 130;
    return count && frames_with_depth ? 0 : 3;
}

static int watch(const char *calibration, unsigned seconds) {
    constexpr auto settle = std::chrono::milliseconds(500);
    constexpr auto poll_interval = std::chrono::milliseconds(200);
    constexpr auto frame_timeout = std::chrono::seconds(2);
    constexpr unsigned max_attempts = 3;
    const auto start = Clock::now();
    const auto end = seconds ? start + std::chrono::seconds(seconds) : Clock::time_point::max();
    auto topology_changed = start;
    auto next_attempt = start;
    unsigned attempts = 0;
    unsigned session = 0;
    bool saw_stream = false;
    std::string previous_topology;
    std::string preferred_port;
    std::vector<uint16_t> pixels(ASTRA_PIXELS);

    const auto event = [&](const char *state, const char *port, const char *detail) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
        std::printf("state=%s elapsed_ms=%lld session=%u port=%s %s\n",
                    state, static_cast<long long>(ms.count()), session, port, detail);
        std::fflush(stdout);
    };
    event("waiting", "-", "");
    while (!interrupted && Clock::now() < end) {
        std::vector<std::string> locations;
        for (const auto& device : list_devices())
            locations.push_back(std::string(device.port) + '/' + std::to_string(device.address));
        std::sort(locations.begin(), locations.end());
        std::string topology;
        for (const auto& location : locations) topology += location + ' ';
        const auto now = Clock::now();
        if (topology != previous_topology) {
            previous_topology = topology;
            topology_changed = now;
            attempts = 0;
            next_attempt = now;
            event("usb", "-", topology.c_str());
        }
        if (locations.empty() || attempts >= max_attempts || now < next_attempt || now - topology_changed < settle) {
            std::this_thread::sleep_for(poll_interval);
            continue;
        }

        ++attempts;
        ++session;
        astra_device device{};
        try {
            astra_camera *raw = nullptr;
            checked(astra_open_calibrated(calibration, preferred_port.empty() ? nullptr : preferred_port.c_str(), &device, &raw));
            std::unique_ptr<astra_camera,decltype(&astra_close)> camera(raw,astra_close);
            preferred_port = device.port;
            checked(astra_start(raw));
            event("starting", device.port, "");
            auto last_frame = Clock::now();
            auto next_report = last_frame + std::chrono::seconds(5);
            astra_frame frame{};
            uint64_t frames = 0;
            uint64_t depth_frames = 0;
            unsigned consecutive_depth = 0;
            bool reported_valid_depth = false;
            while (!interrupted && Clock::now() < end) {
                const int status = astra_read(raw, pixels.data(), pixels.size(), &frame, 250);
                if (status == ASTRA_TIMEOUT) {
                    if (Clock::now() - last_frame >= frame_timeout)
                        throw std::runtime_error("No complete depth frame within two seconds");
                    consecutive_depth = 0;
                    continue;
                }
                checked(status);
                last_frame = Clock::now();
                ++frames;
                if (frames == 1) {
                    saw_stream = true;
                    event("streaming", device.port, "");
                }
                const auto valid = std::count_if(pixels.begin(), pixels.end(), [](uint16_t value) { return value != 0; });
                if (valid >= ASTRA_PIXELS / 100) {
                    ++depth_frames;
                    if (!reported_valid_depth && ++consecutive_depth == 3) {
                        event("valid_depth", device.port, "");
                        reported_valid_depth = true;
                    }
                } else {
                    consecutive_depth = 0;
                }
                if (last_frame >= next_report) {
                    const auto metrics = "frames=" + std::to_string(frames) + " depth_frames=" +
                                         std::to_string(depth_frames) + " rejected=" + std::to_string(frame.rejected_frames);
                    event("stats", device.port, metrics.c_str());
                    attempts = 0;
                    next_report = last_frame + std::chrono::seconds(5);
                }
            }
            checked(astra_stop(raw));
        } catch (const std::exception& error) {
            event("retry", device.port[0] ? device.port : "-", error.what());
            if (attempts >= max_attempts) event("waiting_for_usb_change", "-", "");
        }
        next_attempt = Clock::now() + settle;
    }
    return interrupted ? 130 : (saw_stream ? 0 : 3);
}

static int color(unsigned seconds) {
    size_t total=0;
    if (astra_color_list(nullptr,0,&total)!=ASTRA_OK) throw std::runtime_error(astra_color_error());
    std::vector<astra_color_device> devices(total);
    if (astra_color_list(devices.data(),devices.size(),&total)!=ASTRA_OK) throw std::runtime_error(astra_color_error());
    size_t passed=0;
    for (size_t n=0;n<std::min(total,devices.size()) && !interrupted;++n) {
        astra_color_camera *raw=nullptr;
        if (astra_color_open(devices[n].uid,&raw)!=ASTRA_OK) {
            std::fprintf(stderr,"%s: %s\n",devices[n].uid,astra_color_error());
            continue;
        }
        std::unique_ptr<astra_color_camera,decltype(&astra_color_close)> camera(raw,astra_color_close);
        std::vector<uint8_t> pixels(ASTRA_COLOR_BYTES);
        astra_color_frame frame{};
        uint64_t count=0;
        int64_t first=-1;
        const auto end=Clock::now()+std::chrono::seconds(seconds);
        while (!interrupted && Clock::now()<end) {
            const int result=astra_color_read(raw,pixels.data(),pixels.size(),&frame,500);
            if (result==ASTRA_TIMEOUT) continue;
            if (result!=ASTRA_OK) throw std::runtime_error(astra_color_error());
            if (!count) first=frame.presentation_ns;
            ++count;
        }
        const double elapsed=first>=0 && frame.presentation_ns>first ? (frame.presentation_ns-first)/1e9 : 0;
        std::printf("color_uid=%s frames=%llu width=%u height=%u pixels=BGRA8 fps=%.2f\n",
            devices[n].uid,(unsigned long long)count,frame.width,frame.height,elapsed>0 ? (count-1)/elapsed : 0);
        passed += count!=0;
    }
    return interrupted ? 130 : (total && total==passed ? 0 : 2);
}

int main(int argc,char **argv) {
    @autoreleasepool {
        std::signal(SIGINT,interrupt);
        std::signal(SIGTERM,interrupt);
        try {
            if (argc==2 && std::string(argv[1])=="list") return list();
            if ((argc==3 || argc==4) && std::string(argv[1])=="watch")
                return watch(argv[2], argc==4 ? duration(argv[3]) : 0);
            if (argc==3 && std::string(argv[1])=="color") return color(duration(argv[2]));
            if ((argc==5 || argc==6) && std::string(argv[1])=="depth")
                return depth(argv[2],argv[3],duration(argv[4]),argc==6 ? argv[5] : nullptr);
            std::fprintf(stderr,"Usage: astra-capture list | watch CALIBRATION [SECONDS] | color SECONDS | depth PORT CALIBRATION SECONDS [NEW_OUTPUT_DIR]\n");
            return 64;
        } catch (const std::exception& error) {
            std::fprintf(stderr,"%s\n",error.what());
            return 1;
        }
    }
}
