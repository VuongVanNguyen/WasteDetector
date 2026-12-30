#include <Arduino.h>
#include <ArduinoJson.h>
#include "config.h"
#include "motion.h"
#include "tasks.h"

// HC-SR04
static int measureDistanceCm() {
    digitalWrite(PIN_ULTRASONIC_TRIG, LOW);
    delayMicroseconds(2);
    digitalWrite(PIN_ULTRASONIC_TRIG, HIGH);
    delayMicroseconds(10);
    digitalWrite(PIN_ULTRASONIC_TRIG, LOW);
    long duration = pulseIn(PIN_ULTRASONIC_ECHO, HIGH, 30000);
    if (duration == 0) return -1;
    return (int)(duration * 0.0343f / 2.0f);
}

// Đẩy một event lên Pi; có `key` thì kèm một trường số nguyên.
static void sendEvent(const char* event, const char* key = NULL, int value = 0) {
    JsonDocument doc;
    doc["event"] = event;
    if (key) doc[key] = value;
    serializeJson(doc, UART_PI);
    UART_PI.print('\n');
}

// Chuyển lệnh từ Pi sang Core 1 qua commandQueue.
static void forwardCmd(const char* name, int param) {
    Command_t msg;
    strlcpy(msg.cmd, name, sizeof(msg.cmd));
    msg.param = param;
    xQueueSend(commandQueue, &msg, pdMS_TO_TICKS(10));
}

static const char* errorCodeName(int param) {
    switch (param) {
        case ERR_INVALID_CMD:  return "INVALID_CMD";
        case ERR_HOME_FAILED:  return "HOME_FAILED";
        case ERR_MOTION_FAULT: return "MOTION_FAULT";   // engine da KHOA — xem tasks.h
        default:               return "MOTOR_TIMEOUT";
    }
}

static void sendResponse(const Response_t& resp) {
    JsonDocument doc;
    doc["event"] = resp.event;
    if (strcmp(resp.event, "KNOCK_DONE") == 0)
        doc["seq"]      = resp.param;
    else if (strcmp(resp.event, "ROTATE_DONE") == 0 || strcmp(resp.event, "READY") == 0)
        doc["position"] = resp.param;
    else if (strcmp(resp.event, "JOG_START") == 0)
        doc["dir"]      = resp.param == MOTOR_DIR_CW ? "CW" : "CCW";
    else if (strcmp(resp.event, "JOG_DONE") == 0)
        doc["limit"]    = resp.param != 0;      // true = chạm trần MOTOR_JOG_MAX_MS
    else if (strcmp(resp.event, "ERROR") == 0)
        doc["code"]     = errorCodeName(resp.param);
    else if (strcmp(resp.event, "IR_STATUS") == 0) {
        doc["fault"] = (resp.param & 1) != 0;
        JsonArray covered = doc["covered"].to<JsonArray>();
        JsonArray dead    = doc["dead"].to<JsonArray>();
        for (int t = WASTE_PLASTIC; t <= WASTE_METAL; t++) {
            if (resp.param & (1 << t))       covered.add(t);
            if (resp.param & (1 << (t + 8))) dead.add(t);
        }
        if (const char* why = motionLastFaultReason()) doc["why"] = why;
    }
    serializeJson(doc, UART_PI);
    UART_PI.print('\n');
}

void taskComms(void* pvParameters) {
    pinMode(PIN_ULTRASONIC_TRIG, OUTPUT);
    pinMode(PIN_ULTRASONIC_ECHO, INPUT);

    String inputBuffer;
    inputBuffer.reserve(128);

    bool objectPresent = false;

    // BẢO VỆ: chỉ báo OBJECT_DETECTED khi ống ĐÃ đậu tại HOME và không có chu
    // kỳ nào đang chạy. Core 1 bật cờ này bằng event READY (sau boot-home và
    // sau mỗi lần xả). Thiếu cổng chặn này thì một vật rơi vào lúc ống còn đang
    // quay sẽ khởi động chu kỳ thứ hai chồng lên chu kỳ đang dở — rác xuống sai
    // ngăn, và lệnh ROTATE thứ hai vào hàng đợi lúc vị trí chưa chốt.
    bool readyForObject = false;

    for (;;) {
        int dist     = measureDistanceCm();
        bool detected = (dist > 0 && dist < ULTRASONIC_DETECT_CM);

        if (detected && !objectPresent) {
            objectPresent = true;
            if (readyForObject) {
                sendEvent("OBJECT_DETECTED", "distance", dist);
                readyForObject = false;     // khoá cho tới READY kế tiếp
            }
        } else if (!detected && objectPresent) {
            objectPresent = false;
        }
        // Đọc UART từ Pi 
        while (UART_PI.available()) {
            char ch = UART_PI.read();

            if (ch == '\n') {
                if (inputBuffer.length() == 0) continue;

                JsonDocument doc;
                DeserializationError err = deserializeJson(doc, inputBuffer);
                inputBuffer.clear();

                if (err) continue;  

                const char* cmd = doc["cmd"];
                if (!cmd) continue;

                if      (strcmp(cmd, "KNOCK")     == 0) forwardCmd("KNOCK", doc["count"] | 1);
                else if (strcmp(cmd, "ROTATE")    == 0) forwardCmd("ROTATE", doc["target"] | WASTE_NONE);
                else if (strcmp(cmd, "DISCHARGE") == 0) forwardCmd("DISCHARGE", 0);
                // HOME: lối khôi phục cho Pi — ép ống về HOME (ngăn Thủy tinh) mà không
                // cần một chu kỳ đầy đủ. KHÔNG gỡ được chốt FAULT — cái đó cần người.
                else if (strcmp(cmd, "HOME")      == 0) forwardCmd("HOME", 0);
                // UNLOCK: người vận hành xác nhận dây thẳng + ống ở Thủy tinh (mo_khoa.py).
                // Pi KHÔNG BAO GIỜ được tự gửi lệnh này.
                else if (strcmp(cmd, "UNLOCK")    == 0) forwardCmd("UNLOCK", 0);
                // Quay tay từ Pi: phải gửi LẶP LẠI để giữ quay (JOG_REMOTE_TIMEOUT_MS).
                // Thiếu/sai "dir" = dừng.
                else if (strcmp(cmd, "JOG")       == 0) {
                    const char* dir = doc["dir"] | "";
                    remoteJogRequest(strcmp(dir, "CW")  == 0 ? MOTOR_DIR_CW
                                   : strcmp(dir, "CCW") == 0 ? MOTOR_DIR_CCW : JOG_NONE);
                }
                else if (strcmp(cmd, "STOP")      == 0) remoteStopRequest();
                else if (strcmp(cmd, "PING")      == 0) sendEvent("ALIVE");

            } else if (ch != '\r') {
                if (inputBuffer.length() < 256)
                    inputBuffer += ch;
            }
        }

        Response_t resp;
        while (xQueueReceive(responseQueue, &resp, 0) == pdTRUE) {
            // READY = ống đã đậu tại HOME → mở cổng nhận vật. ERROR không mở
            // cổng: khi Core 1 báo lỗi (nhất là MOTION_FAULT) thì phải có người
            // xử lý, không được tự nhận vật tiếp.
            if (strcmp(resp.event, "READY") == 0) readyForObject = true;
            sendResponse(resp);
        }

        vTaskDelay(pdMS_TO_TICKS(ULTRASONIC_POLL_MS));
    }
}

