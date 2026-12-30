#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// ============================================================
// Command structure: Core 0 (taskComms) → Core 1 (taskRealtime)
// ============================================================
typedef struct {
    char cmd[16];   // "KNOCK", "ROTATE", "DISCHARGE", "HOME", "UNLOCK"
    int  param;     // KNOCK: count | ROTATE: waste target | DISCHARGE/HOME: unused
} Command_t;

// ============================================================
// Response structure: Core 1 (taskRealtime) → Core 0 (taskComms)
// ============================================================
// Mã lỗi trong Response_t.param khi event == "ERROR". Giá trị này là HỢP ĐỒNG
// với errorCodeName() trong task_comms.cpp (đổi tên chuỗi gửi Pi ở đó).
enum ErrCode {
    ERR_MOTOR_TIMEOUT = 0,
    ERR_INVALID_CMD   = 1,
    ERR_HOME_FAILED   = 2,
    ERR_MOTION_FAULT  = 3,
};

typedef struct {
    char event[20]; // "KNOCK_DONE", "ROTATE_DONE", "DISCHARGE_DONE", "READY", "ERROR"
                    // READY = ong da ve diem dau HOME (ngan Thuy tinh) sau khi xa.
                    // Pi KHONG duoc nhan vat moi truoc khi thay event nay.
    int  param;     // KNOCK_DONE: seq | ROTATE_DONE/READY: position
                    // ERROR: một giá trị ErrCode | IR_STATUS: motionIrStatus() | others: 0
                    //
                    // MOTION_FAULT la CHOT: engine da khoa va se TU CHOI moi
                    // lenh quay cho toi khi co nguoi thao xoan day roi mo khoa
                    // (motionUnlockIfAtHome). Pi phai dung han chu ky, log loi,
                    // KHONG thu lai tu dong.
} Response_t;

extern QueueHandle_t commandQueue;
extern QueueHandle_t responseQueue;

// ============================================================
// Điều khiển tay từ Pi (dieu_khien_motor.py) — Core 0 gọi, Core 1 đọc
// ============================================================
// KHÔNG đi qua commandQueue: lệnh JOG nằm chờ trong hàng đợi lúc Core 1 bận sẽ
// làm ống tự quay SAU khi người đã thả phím. Ở đây yêu cầu cũ tự hết hạn.
#define JOG_NONE (-1)
void remoteJogRequest(int dir);   // MOTOR_DIR_CW / MOTOR_DIR_CCW / JOG_NONE = dừng
void remoteStopRequest();         // như bấm nút DỪNG: hủy lệnh quay + jog

// ============================================================
// Task entry points
// ============================================================
void taskRealtime(void* pvParameters);   // Core 1 — servo, motor, IR
void taskComms(void* pvParameters);      // Core 0 — UART, HC-SR04
