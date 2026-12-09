/*
 * [INPUT]: USB 端口标识、设备专属深度转换表、调用方帧缓冲区。
 * [OUTPUT]: 枚举、按端口或标定身份打开、开关流与毫米深度帧的 C 接口。
 * [POS]: 采集工具和其他调用方的接口。一个句柄只由一个线程操作。
 * [PROTOCOL]: Update this header on change, then check AGENTS.md
 */
#ifndef ASTRA_CAPTURE_H
#define ASTRA_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { ASTRA_WIDTH = 640, ASTRA_HEIGHT = 480, ASTRA_PIXELS = ASTRA_WIDTH * ASTRA_HEIGHT };
enum { ASTRA_OK = 0, ASTRA_TIMEOUT = 1, ASTRA_ERROR = -1 };

typedef struct astra_camera astra_camera;
typedef struct {
    char port[32];
    uint8_t bus;
    uint8_t address;
} astra_device;
typedef struct {
    uint64_t frame_number;
    uint32_t device_ticks;
    uint64_t host_monotonic_ns;
    uint64_t rejected_frames;
} astra_frame;

/* capacity=0 返回设备数量。结果按写入数量截断，total 始终返回实际总数。 */
int astra_list(astra_device *output, size_t capacity, size_t *total);
int astra_open(const char *port, const char *calibration_file, astra_camera **camera);
/* 每次枚举后以标定文件内的完整序列号确认设备。preferred_port 可为空。 */
int astra_open_calibrated(const char *calibration_file, const char *preferred_port,
                         astra_device *device, astra_camera **camera);
int astra_start(astra_camera *camera);
/* 成功时写 ASTRA_PIXELS 个像素。0 表示无有效深度。 */
int astra_read(astra_camera *camera, uint16_t *pixels, size_t capacity,
               astra_frame *frame, unsigned timeout_ms);
typedef struct { float fx, fy, cx, cy; } astra_depth_intrinsics;
int astra_get_depth_intrinsics(const astra_camera *camera, astra_depth_intrinsics *intrinsics);
int astra_stop(astra_camera *camera);
void astra_close(astra_camera *camera);
const char *astra_error(void);

enum { ASTRA_COLOR_MAX_WIDTH = 1280, ASTRA_COLOR_MAX_HEIGHT = 800,
       ASTRA_COLOR_BYTES = ASTRA_COLOR_MAX_WIDTH * ASTRA_COLOR_MAX_HEIGHT * 4 };
typedef struct astra_color_camera astra_color_camera;
typedef struct { char uid[128]; } astra_color_device;
typedef struct {
    uint64_t frame_number;
    int64_t presentation_ns;
    uint64_t host_monotonic_ns;
    uint32_t width, height, stride_bytes, data_bytes;
} astra_color_frame;

/* 彩色流是独立的 UVC 会话。输出为 BGRA8，帧结构报告原始分辨率。 */
int astra_color_list(astra_color_device *output, size_t capacity, size_t *total);
int astra_color_open(const char *uid, astra_color_camera **camera);
int astra_color_read(astra_color_camera *camera, uint8_t *pixels, size_t capacity,
                    astra_color_frame *frame, unsigned timeout_ms);
void astra_color_close(astra_color_camera *camera);
const char *astra_color_error(void);

#ifdef __cplusplus
}
#endif
#endif
