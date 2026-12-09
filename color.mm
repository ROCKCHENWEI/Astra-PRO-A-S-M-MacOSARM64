/*
 * [INPUT]: AVFoundation 外置 UVC 设备、UID 和调用方帧缓冲区。
 * [OUTPUT]: BGRA8 彩色帧及其采集时间。
 * [POS]: 用户态彩色后端。与深度 USB 会话分别打开。
 * [PROTOCOL]: Update this header on change, then check AGENTS.md
 */
#import <AVFoundation/AVFoundation.h>
#include "astra.h"
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

using ColorClock = std::chrono::steady_clock;
namespace {
thread_local std::string color_error;
NSArray<AVCaptureDevice*> *cameras() {
    auto session = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeExternal]
        mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified];
    auto result = [[NSMutableArray alloc] init];
    for (AVCaptureDevice *device in session.devices)
        if ([device.localizedName isEqualToString:@"Astra Pro HD Camera"]) [result addObject:device];
    return result;
}
template<class F> int invoke(F action) {
    @autoreleasepool {
        try { color_error.clear(); return action(); }
        catch (const std::exception& error) { color_error=error.what(); return ASTRA_ERROR; }
    }
}
}

@interface AstraColorBuffer : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate> {
@public
    std::mutex mutex;
    std::condition_variable ready;
    std::array<uint8_t,ASTRA_COLOR_BYTES> pixels;
    astra_color_frame frame;
    bool wrong_geometry;
    size_t received_width, received_height;
    OSType received_format;
}
@end
@implementation AstraColorBuffer
- (void)captureOutput:(AVCaptureOutput*)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection*)connection {
    (void)output; (void)connection;
    auto image = CMSampleBufferGetImageBuffer(sample);
    if (!image) return;
    std::lock_guard<std::mutex> guard(mutex);
    const auto width=CVPixelBufferGetWidth(image), height=CVPixelBufferGetHeight(image);
    const auto stride=CVPixelBufferGetBytesPerRow(image), packed_stride=width*4;
    if (!width || width>ASTRA_COLOR_MAX_WIDTH || !height || height>ASTRA_COLOR_MAX_HEIGHT ||
        CVPixelBufferGetPixelFormatType(image)!=kCVPixelFormatType_32BGRA || stride < packed_stride) {
        wrong_geometry = true;
        received_width = CVPixelBufferGetWidth(image);
        received_height = CVPixelBufferGetHeight(image);
        received_format = CVPixelBufferGetPixelFormatType(image);
        ready.notify_one();
        return;
    }
    if (CVPixelBufferLockBaseAddress(image,kCVPixelBufferLock_ReadOnly)!=kCVReturnSuccess) return;
    auto source = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(image));
    if (source) {
        for (size_t row=0; row<height; ++row)
            std::memcpy(pixels.data()+row*packed_stride,source+row*stride,packed_stride);
        frame.width=uint32_t(width);
        frame.height=uint32_t(height);
        frame.stride_bytes=uint32_t(packed_stride);
        frame.data_bytes=uint32_t(packed_stride*height);
        auto pts = CMSampleBufferGetPresentationTimeStamp(sample);
        ++frame.frame_number;
        frame.presentation_ns = CMTIME_IS_NUMERIC(pts) ? CMTimeConvertScale(pts,1000000000,kCMTimeRoundingMethod_Default).value : -1;
        frame.host_monotonic_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            ColorClock::now().time_since_epoch()).count());
        ready.notify_one();
    }
    CVPixelBufferUnlockBaseAddress(image,kCVPixelBufferLock_ReadOnly);
}
@end

struct astra_color_camera {
    AVCaptureSession *session = nil;
    AVCaptureVideoDataOutput *output = nil;
    dispatch_queue_t queue = nil;
    AstraColorBuffer *buffer = nil;
    uint64_t delivered = 0;
    ~astra_color_camera() {
        [session stopRunning];
        [output setSampleBufferDelegate:nil queue:nil];
        if (queue) dispatch_sync(queue,^{});
    }
};

int astra_color_list(astra_color_device *out, size_t capacity, size_t *total) {
    return invoke([&]{
        if (!total || (capacity && !out)) throw std::runtime_error("Invalid color list");
        *total = 0;
        for (AVCaptureDevice *device in cameras()) {
            const char *uid = device.uniqueID.UTF8String;
            if (!uid || std::strlen(uid)>=sizeof(astra_color_device::uid)) continue;
            if (*total<capacity) std::strcpy(out[*total].uid,uid);
            ++*total;
        }
        return ASTRA_OK;
    });
}
int astra_color_open(const char *uid, astra_color_camera **camera) {
    return invoke([&]{
        if (!uid || !camera) throw std::runtime_error("Invalid color session");
        *camera = nullptr;
        if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo] != AVAuthorizationStatusAuthorized)
            throw std::runtime_error("Camera access is required for this terminal");
        AVCaptureDevice *selected = nil;
        auto identity = [NSString stringWithUTF8String:uid];
        for (AVCaptureDevice *device in cameras()) if ([device.uniqueID isEqualToString:identity]) { selected=device; break; }
        if (!selected) throw std::runtime_error("Astra UVC device was not found");

        auto stream = std::make_unique<astra_color_camera>();
        stream->session = [[AVCaptureSession alloc] init];
        stream->output = [[AVCaptureVideoDataOutput alloc] init];
        NSError *error = nil;
        auto input = [AVCaptureDeviceInput deviceInputWithDevice:selected error:&error];
        if (!input || ![stream->session canAddInput:input])
            throw std::runtime_error("Cannot configure Astra UVC input");
        [stream->session addInput:input];
        if (![stream->session canAddOutput:stream->output])
            throw std::runtime_error("Cannot configure Astra UVC output");
        [stream->session addOutput:stream->output];
        if (![stream->session canSetSessionPreset:AVCaptureSessionPreset640x480])
            throw std::runtime_error("UVC VGA profile unavailable");
        stream->session.sessionPreset = AVCaptureSessionPreset640x480;
        stream->output.videoSettings = @{(NSString*)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_32BGRA)};
        stream->output.alwaysDiscardsLateVideoFrames = YES;
        stream->queue = dispatch_queue_create("astra.uvc.sample",DISPATCH_QUEUE_SERIAL);
        stream->buffer = [[AstraColorBuffer alloc] init];
        [stream->output setSampleBufferDelegate:stream->buffer queue:stream->queue];
        [stream->session startRunning];
        *camera = stream.release();
        return ASTRA_OK;
    });
}
int astra_color_read(astra_color_camera *camera, uint8_t *pixels, size_t capacity,
                    astra_color_frame *frame, unsigned timeout_ms) {
    return invoke([&]{
        if (!camera || !pixels || !frame || capacity<ASTRA_COLOR_BYTES || !timeout_ms)
            throw std::runtime_error("Invalid color buffer or timeout");
        auto buffer = camera->buffer;
        std::unique_lock<std::mutex> lock(buffer->mutex);
        const bool ready = buffer->ready.wait_for(lock,std::chrono::milliseconds(timeout_ms),[&]{
            return buffer->wrong_geometry || buffer->frame.frame_number != camera->delivered;
        });
        if (!ready) return ASTRA_TIMEOUT;
        if (buffer->wrong_geometry) throw std::runtime_error("Unexpected UVC frame geometry " +
            std::to_string(buffer->received_width) + "x" + std::to_string(buffer->received_height) +
            " format " + std::to_string(buffer->received_format));
        std::memcpy(pixels,buffer->pixels.data(),buffer->frame.data_bytes);
        *frame = buffer->frame;
        camera->delivered = frame->frame_number;
        return ASTRA_OK;
    });
}
void astra_color_close(astra_color_camera *camera) { @autoreleasepool { delete camera; } }
const char *astra_color_error() { return color_error.c_str(); }
