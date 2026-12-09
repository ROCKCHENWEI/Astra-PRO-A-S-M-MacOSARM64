/*
 * [INPUT]: 两台 Astra 的 USB 描述符、PS1080 读参协议、逐机毫米转换表。
 * [OUTPUT]: 经标定身份核对的会话与有边界校验的 640×480 深度帧。
 * [POS]: 用户态 USB 后端。调用方通过 astra.h 访问。
 * [PROTOCOL]: Update this header on change, then check AGENTS.md
 */
#include "astra.h"
#include <libusb.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using Clock = std::chrono::steady_clock;
namespace {
constexpr uint16_t kVendor = 0x2bc5, kProduct = 0x0403;
constexpr uint16_t kGet = 2, kSet = 3, kStreamMode = 6;
constexpr uint16_t kDepthFormat = 18, kDepthResolution = 19, kDepthFps = 20;
constexpr size_t kPayloadSize = ASTRA_PIXELS * 11 / 8;
constexpr size_t kHeaderSize = 12;
constexpr uint8_t kDepthEndpoint = 0x81;
constexpr size_t kTransferBytes = 512 * 120;
thread_local std::string last_error;

struct CalibrationMismatch : std::runtime_error {
    CalibrationMismatch() : std::runtime_error("Calibration belongs to a different device") {}
};

uint16_t u16(const uint8_t *p) { return uint16_t(p[0] | (p[1] << 8)); }
void put16(uint8_t *p, uint16_t value) { p[0] = value & 255; p[1] = value >> 8; }
void check(int status, const char *operation) {
    if (status < 0) throw std::runtime_error(std::string(operation) + ": " + libusb_error_name(status));
}

struct Context {
    libusb_context *value = nullptr;
    Context() { check(libusb_init(&value), "libusb_init"); }
    ~Context() { libusb_exit(value); }
};

struct DeviceList {
    libusb_device **items = nullptr;
    ssize_t count;
    explicit DeviceList(Context& context) : count(libusb_get_device_list(context.value, &items)) {
        check(int(count), "libusb_get_device_list");
    }
    ~DeviceList() { libusb_free_device_list(items, 1); }
};

bool describe(libusb_device *usb, astra_device& device) {
    libusb_device_descriptor descriptor{};
    if (libusb_get_device_descriptor(usb, &descriptor) != 0 ||
        descriptor.idVendor != kVendor || descriptor.idProduct != kProduct) return false;
    uint8_t chain[8];
    const int length = libusb_get_port_numbers(usb, chain, sizeof(chain));
    if (length <= 0) return false;
    device.bus = libusb_get_bus_number(usb);
    device.address = libusb_get_device_address(usb);
    std::string port = std::to_string(device.bus) + "-";
    for (int n = 0; n < length; ++n) {
        if (n) port += '.';
        port += std::to_string(chain[n]);
    }
    if (port.size() >= sizeof(device.port)) return false;
    std::memcpy(device.port, port.c_str(), port.size() + 1);
    return true;
}

template<class F> int apply(F operation) {
    try { last_error.clear(); return operation(); }
    catch (const std::exception& error) { last_error = error.what(); return ASTRA_ERROR; }
}
}

struct astra_camera {
    Context context;
    libusb_device_handle *device = nullptr;
    bool claimed = false;
    bool streaming = false;
    bool queueing = false;
    int io_error = 0;
    struct Transfer {
        astra_camera *owner = nullptr;
        libusb_transfer *request = nullptr;
        std::array<uint8_t,kTransferBytes> bytes;
        bool active = false;
    };
    std::array<Transfer,8> transfers;
    uint16_t sequence = 0;
    std::vector<std::pair<uint16_t, uint16_t>> saved;
    std::array<uint16_t, 2048> lut{};
    astra_depth_intrinsics intrinsics{};
    bool has_intrinsics = false;
    std::vector<uint8_t> pending;
    std::vector<uint8_t> image;
    bool assembling = false;
    uint16_t next_packet = 0;
    uint64_t frame_number = 0, rejected = 0;

    ~astra_camera() {
        if (device) {
            if (streaming || !saved.empty()) {
                try { stop(); } catch (const std::exception&) {}
            }
            drain();
            if (claimed) libusb_release_interface(device, 0);
            libusb_close(device);
        }
    }

    std::vector<uint8_t> rpc(uint16_t opcode, uint16_t a = 0, uint16_t b = 0, unsigned words = 0) {
        const uint16_t id = sequence++;
        std::array<uint8_t, 12> request{};
        put16(request.data(), 0x4d47);
        put16(request.data() + 2, words);
        put16(request.data() + 4, opcode);
        put16(request.data() + 6, id);
        put16(request.data() + 8, a);
        put16(request.data() + 10, b);
        const int size = 8 + 2 * words;
        int result = libusb_control_transfer(device, 0x40, 0, 0, 0, request.data(), size, 1000);
        check(result, "USB command");
        if (result != size) throw std::runtime_error("Incomplete USB command");
        std::array<uint8_t, 512> reply{};
        result = libusb_control_transfer(device, 0xc0, 0, 0, 0, reply.data(), reply.size(), 1000);
        check(result, "USB reply");
        if (result < 10 || u16(reply.data()) != 0x4252 || u16(reply.data() + 4) != opcode ||
            u16(reply.data() + 6) != id || 8 + 2 * u16(reply.data() + 2) != result ||
            u16(reply.data() + 8) != 0) throw std::runtime_error("Unexpected Astra reply for command " + std::to_string(opcode));
        return {reply.begin() + 10, reply.begin() + result};
    }

    uint16_t get(uint16_t key) {
        auto value = rpc(kGet, key, 0, 1);
        if (value.size() != 2) throw std::runtime_error("Invalid parameter response");
        return u16(value.data());
    }
    void set(uint16_t key, uint16_t value) { rpc(kSet, key, value, 2); }

    void load(const char *path, const std::string& serial) {
        std::ifstream input(path, std::ios::binary);
        std::array<char, 11> identity{};
        std::array<uint8_t, 4096> table{};
        if (!input.read(identity.data(), identity.size()))
            throw std::runtime_error("Calibration file missing or truncated");
        if (std::string(identity.data(), identity.size()) != serial) throw CalibrationMismatch();
        if (!input.read(reinterpret_cast<char*>(table.data()), table.size()))
            throw std::runtime_error("Calibration table is truncated");
        if (input.peek() != std::char_traits<char>::eof()) {
            static_assert(sizeof(float)==4,"32-bit calibration values required");
            static_assert(sizeof(astra_depth_intrinsics)==16,"Unexpected calibration layout");
            if (!input.read(reinterpret_cast<char*>(&intrinsics),sizeof(intrinsics)) ||
                input.peek()!=std::char_traits<char>::eof() ||
                !std::isfinite(intrinsics.fx) || !std::isfinite(intrinsics.fy) ||
                !(intrinsics.fx>0 && intrinsics.fy>0 &&
                  intrinsics.cx>=0 && intrinsics.cx<ASTRA_WIDTH && intrinsics.cy>=0 && intrinsics.cy<ASTRA_HEIGHT))
                throw std::runtime_error("Invalid depth projection calibration");
            has_intrinsics=true;
        }
        size_t valid = 0;
        for (size_t k = 0; k < lut.size(); ++k) {
            uint16_t value = u16(table.data() + k * 2);
            lut[k] = value > 10000 ? 0 : value;
            valid += lut[k] != 0;
        }
        if (valid < 128 || lut[0])
            throw std::runtime_error("Invalid depth calibration table");
    }

    void open_usb(libusb_device *usb, const char *calibration_file) {
        check(libusb_open(usb, &device), "Open Astra");
        try {
            check(libusb_claim_interface(device, 0), "Claim depth interface");
            claimed = true;
            sequence = 0;
            const auto version = rpc(0);
            const std::array<uint8_t,4> tested_version{8,5,34,0};
            if (version.size() < tested_version.size() ||
                !std::equal(tested_version.begin(), tested_version.end(), version.begin()))
                throw std::runtime_error("This firmware has not been validated");
            const auto response = rpc(37);
            const auto end = std::find(response.begin(), response.end(), 0);
            load(calibration_file, std::string(response.begin(),end));
        } catch (...) {
            if (claimed) libusb_release_interface(device, 0);
            libusb_close(device);
            device = nullptr;
            claimed = false;
            throw;
        }
        image.reserve(kPayloadSize);
        pending.reserve(131072);
    }

    astra_device open(const char *port, const char *calibration_file, bool find_by_identity = false) {
        DeviceList devices(context);
        std::string unavailable;
        // 首先试上次端口。重新插入其他端口时，仍逐个核对固件身份。
        for (int pass = port ? 0 : 1; pass <= (find_by_identity ? 1 : 0); ++pass) {
            for (ssize_t n = 0; n < devices.count; ++n) {
                astra_device info{};
                if (!describe(devices.items[n], info)) continue;
                const bool preferred = port && std::strcmp(info.port, port) == 0;
                if (preferred != (pass == 0)) continue;
                try {
                    open_usb(devices.items[n], calibration_file);
                    return info;
                } catch (const CalibrationMismatch&) {
                    if (!find_by_identity) throw;
                } catch (const std::runtime_error& error) {
                    if (!find_by_identity) throw;
                    unavailable = error.what();
                }
            }
        }
        if (!unavailable.empty()) throw std::runtime_error(unavailable);
        throw std::runtime_error(find_by_identity ? "Calibrated Astra was not found" : "Astra USB port was not found");
    }

    static void LIBUSB_CALL receive(libusb_transfer *request) {
        auto& transfer = *static_cast<Transfer*>(request->user_data);
        auto& camera = *transfer.owner;
        transfer.active = false;
        if (!camera.queueing || camera.io_error) return;
        if (request->status != LIBUSB_TRANSFER_COMPLETED) {
            camera.io_error = request->status == LIBUSB_TRANSFER_NO_DEVICE ?
                LIBUSB_ERROR_NO_DEVICE : LIBUSB_ERROR_IO;
            return;
        }
        try {
            if (request->actual_length < 0 || size_t(request->actual_length) > transfer.bytes.size() ||
                camera.pending.size() + size_t(request->actual_length) > 2*kPayloadSize)
                throw std::runtime_error("Invalid depth transfer size");
            camera.pending.insert(camera.pending.end(),transfer.bytes.begin(),
                                  transfer.bytes.begin() + request->actual_length);
        } catch (const std::exception&) {
            camera.io_error = LIBUSB_ERROR_OVERFLOW;
            return;
        }
        const int result = libusb_submit_transfer(request);
        if (result == 0) transfer.active = true;
        else camera.io_error = result;
    }

    void queue() {
        io_error = 0;
        queueing = true;
        for (auto& transfer : transfers) {
            transfer.owner = this;
            transfer.request = libusb_alloc_transfer(0);
            if (!transfer.request) throw std::runtime_error("Cannot allocate USB transfer");
            libusb_fill_bulk_transfer(transfer.request,device,kDepthEndpoint,transfer.bytes.data(),
                transfer.bytes.size(),receive,&transfer,0);
            check(libusb_submit_transfer(transfer.request), "Queue depth transfer");
            transfer.active = true;
        }
    }

    void drain() noexcept {
        queueing = false;
        for (auto& transfer : transfers)
            if (transfer.active) libusb_cancel_transfer(transfer.request);
        while (std::any_of(transfers.begin(),transfers.end(),[](const auto& item){return item.active;})) {
            timeval interval{0,100000};
            libusb_handle_events_timeout(context.value,&interval);
        }
        for (auto& transfer : transfers) {
            if (transfer.request) libusb_free_transfer(transfer.request);
            transfer.request = nullptr;
        }
    }

    void start() {
        if (streaming || !saved.empty() || get(kStreamMode) != 0)
            throw std::runtime_error("Depth session is already active");
        pending.clear();
        image.clear();
        assembling = false;
        frame_number = rejected = 0;
        constexpr std::array<std::pair<uint16_t,uint16_t>,3> settings{{
            {kDepthFormat,3}, {kDepthResolution,1}, {kDepthFps,30}
        }};
        try {
            for (const auto& [key, target] : settings) {
                const auto previous = get(key);
                if (previous != target) saved.emplace_back(key, previous);
                // 断电后读回值可能已经匹配，仍需重新下发，让深度档位生效。
                set(key, target);
            }
            queue();
            streaming = true;
            set(kStreamMode, 2);
        } catch (const std::exception&) {
            drain();
            try { stop(); } catch (const std::exception&) {}
            throw;
        }
    }

    void stop() {
        drain();
        if (streaming) {
            set(kStreamMode, 0);
            streaming = false;
        }
        while (!saved.empty()) {
            set(saved.back().first, saved.back().second);
            saved.pop_back();
        }
    }

    bool parse(uint16_t *pixels, astra_frame& frame) {
        size_t offset = 0;
        while (pending.size() - offset >= kHeaderSize) {
            const auto *packet = pending.data() + offset;
            const auto kind = u16(packet + 2);
            const auto id = u16(packet + 4);
            const auto size = unsigned(packet[6]) * 256 + packet[7];
            if (packet[0] != 'R' || packet[1] != 'B' ||
                (kind != 0x7100 && kind != 0x7200 && kind != 0x7500) || size < kHeaderSize) {
                ++offset;
                if (assembling) ++rejected;
                assembling = false;
                continue;
            }
            if (pending.size() - offset < size) break;
            offset += size;
            if (kind == 0x7100) {
                if (assembling) ++rejected;
                assembling = true;
                image.clear();
            } else if (assembling && uint8_t(id) != uint8_t(next_packet)) {
                ++rejected;
                assembling = false;
            }
            next_packet = uint16_t(id + 1);
            if (!assembling) continue;
            const size_t bytes = size - kHeaderSize;
            if (image.size() + bytes > kPayloadSize) {
                ++rejected;
                assembling = false;
                continue;
            }
            image.insert(image.end(), packet + kHeaderSize, packet + size);
            if (kind != 0x7500) continue;
            assembling = false;
            if (image.size() != kPayloadSize) { ++rejected; continue; }

            unsigned bits = 0;
            uint32_t accumulator = 0;
            size_t position = 0;
            for (uint8_t byte : image) {
                accumulator = (accumulator << 8) | byte;
                bits += 8;
                if (bits < 11) continue;
                bits -= 11;
                pixels[position++] = lut[(accumulator >> bits) & 0x7ff];
            }
            const auto ticks = uint32_t(u16(packet + 8)) | (uint32_t(u16(packet + 10)) << 16);
            frame = {++frame_number, ticks, uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                Clock::now().time_since_epoch()).count()), rejected};
            pending.erase(pending.begin(), pending.begin() + offset);
            return true;
        }
        pending.erase(pending.begin(), pending.begin() + offset);
        return false;
    }

    int read(uint16_t *pixels, astra_frame& frame, unsigned timeout_ms) {
        if (!streaming) throw std::runtime_error("Depth session is stopped");
        const auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            check(io_error, "Depth transfer");
            if (parse(pixels, frame)) return ASTRA_OK;
            const auto left = std::chrono::duration_cast<std::chrono::microseconds>(end - Clock::now()).count();
            if (left <= 0) return ASTRA_TIMEOUT;
            timeval interval{left / 1000000,static_cast<suseconds_t>(left % 1000000)};
            const int status = libusb_handle_events_timeout(context.value,&interval);
            if (status != LIBUSB_ERROR_INTERRUPTED) check(status,"USB event wait");
        }
    }
};

int astra_list(astra_device *out, size_t capacity, size_t *total) {
    return apply([&]{
        if (!total || (capacity && !out)) throw std::runtime_error("Invalid device list");
        Context context;
        DeviceList devices(context);
        *total = 0;
        for (ssize_t n = 0; n < devices.count; ++n) {
            astra_device info{};
            if (!describe(devices.items[n],info)) continue;
            if (*total < capacity) out[*total] = info;
            ++*total;
        }
        return ASTRA_OK;
    });
}
int astra_open(const char *port, const char *calibration_file, astra_camera **camera) {
    return apply([&]{
        if (!port || !calibration_file || !camera) throw std::runtime_error("Invalid open arguments");
        *camera = nullptr;
        auto session = std::make_unique<astra_camera>();
        session->open(port,calibration_file);
        *camera = session.release();
        return ASTRA_OK;
    });
}
int astra_open_calibrated(const char *calibration_file, const char *preferred_port,
                         astra_device *device, astra_camera **camera) {
    return apply([&]{
        if (!calibration_file || !device || !camera) throw std::runtime_error("Invalid calibrated open arguments");
        *camera = nullptr;
        auto session = std::make_unique<astra_camera>();
        *device = session->open(preferred_port,calibration_file,true);
        *camera = session.release();
        return ASTRA_OK;
    });
}
int astra_start(astra_camera *camera) { return apply([&]{ if (!camera) throw std::runtime_error("Invalid session"); camera->start(); return ASTRA_OK; }); }
int astra_read(astra_camera *camera,uint16_t *pixels,size_t capacity,astra_frame *frame,unsigned timeout_ms) {
    return apply([&]{
        if (!camera || !pixels || !frame || capacity < ASTRA_PIXELS || timeout_ms == 0)
            throw std::runtime_error("Invalid frame buffer or timeout");
        return camera->read(pixels,*frame,timeout_ms);
    });
}
int astra_get_depth_intrinsics(const astra_camera *camera, astra_depth_intrinsics *intrinsics) {
    return apply([&]{
        if (!camera || !intrinsics || !camera->has_intrinsics)
            throw std::runtime_error("Depth projection calibration unavailable");
        *intrinsics=camera->intrinsics;
        return ASTRA_OK;
    });
}
int astra_stop(astra_camera *camera) { return apply([&]{ if (!camera) throw std::runtime_error("Invalid session"); camera->stop(); return ASTRA_OK; }); }
void astra_close(astra_camera *camera) { delete camera; }
const char *astra_error() { return last_error.c_str(); }
