// ============================================================================
// Test servo ĐỘC LẬP (chỉ ESP32, không cần Pi) — logic y hệt production
// ============================================================================
// Khởi tạo servo, doKnock() và doDischarge()-phần-cửa được SAO CHÉP nguyên từ
// task_realtime.cpp (cùng chân, 50Hz, SERVO_MIN/MAX_US, cùng góc/DWELL/SETTLE/
// INTERVAL từ config.h, cùng allocateTimer, chạy trên Core 1). Khác duy nhất:
// pushResponse() → in ra Serial. Sửa task_realtime.cpp thì sửa lại ở đây.
//
// Chạy:  pio run -e servo_test -t upload   rồi   pio device monitor
// BẤM TỪNG PHÍM (không cần Enter) trong serial monitor 115200:
//
//   k   gõ 3 lần          (= {"cmd":"KNOCK","count":3} từ Pi)
//   o   gõ 1 lần
//   l   gõ 3 lần × 10 chu kỳ (thử độ bền / lệch tích luỹ / servo nóng)
//   d   mở-đóng cửa xả    (= phần servo của lệnh DISCHARGE, KHÔNG quay ống)
//   z   gõ → góc nghỉ (REST)      x  gõ → góc đập (STRIKE), giữ nguyên
//   v   cửa → góc MỞ              c  cửa → góc ĐÓNG
//   i   in thông số hiện tại      h  trợ giúp
//
// ⚠️ Cấp servo bằng buck 5.2V, KHÔNG bằng USB laptop. Cuối mỗi lần chạy có in
//    "Ly do khoi dong" — BROWNOUT nghĩa là nguồn sụt khi servo giật.
// ============================================================================

#include <Arduino.h>
#include <ESP32Servo.h>
#include <esp_system.h>
#include "config.h"

static Servo servoKnock;
static Servo servoDoor;

// --- Sao chép từ task_realtime.cpp, thay pushResponse bằng Serial ---------------
static inline void pushResponse(const char* event, int param) {
    Serial.printf("  >> event: %s param=%d  (t=%lu ms)\n", event, param, (unsigned long)millis());
}

static void doKnock(int count) {
    const TickType_t period = pdMS_TO_TICKS(KNOCK_INTERVAL_MS);

    for (int i = 1; i <= count; i++) {
        TickType_t t0 = xTaskGetTickCount();

        Serial.printf("  [KNOCK] #%d STRIKE -> %d\n", i, KNOCK_STRIKE_ANGLE);
        servoKnock.write(KNOCK_STRIKE_ANGLE);
        vTaskDelay(pdMS_TO_TICKS(KNOCK_DWELL_MS));

        servoKnock.write(KNOCK_REST_ANGLE);
        vTaskDelay(pdMS_TO_TICKS(KNOCK_SETTLE_MS));

        pushResponse("KNOCK_DONE", i);

        if (i < count) {
            TickType_t elapsed = xTaskGetTickCount() - t0;
            if (elapsed < period) vTaskDelay(period - elapsed);
        }
    }
}

// Phần servo của doDischarge() — bỏ motionGoHome() vì không có động cơ ống.
static void doDoor() {
    Serial.printf("  [DOOR] MO -> %d\n", DOOR_OPEN_ANGLE);
    servoDoor.write(DOOR_OPEN_ANGLE);
    vTaskDelay(pdMS_TO_TICKS(DOOR_HOLD_MS));

    Serial.printf("  [DOOR] DONG -> %d\n", DOOR_CLOSE_ANGLE);
    servoDoor.write(DOOR_CLOSE_ANGLE);
    vTaskDelay(pdMS_TO_TICKS(DOOR_SETTLE_MS));

    pushResponse("DISCHARGE_DONE", 0);
}
// ---------------------------------------------------------------------------------

static const char* resetReasonName() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:  return "POWERON (cap dien / nhan EN)";
        case ESP_RST_SW:       return "SW";
        case ESP_RST_BROWNOUT: return "BROWNOUT (SUT AP NGUON)";
        case ESP_RST_PANIC:    return "PANIC (loi code)";
        case ESP_RST_WDT: case ESP_RST_TASK_WDT: case ESP_RST_INT_WDT: return "WATCHDOG";
        default:               return "khac";
    }
}

static void printInfo() {
    Serial.printf("Go   : GPIO%d attached=%d | rest=%d strike=%d | dwell=%dms settle=%dms interval=%dms\n",
                  PIN_SERVO_KNOCK, servoKnock.attached(), KNOCK_REST_ANGLE, KNOCK_STRIKE_ANGLE,
                  KNOCK_DWELL_MS, KNOCK_SETTLE_MS, KNOCK_INTERVAL_MS);
    Serial.printf("Cua  : GPIO%d attached=%d | dong=%d mo=%d | giu=%dms settle=%dms\n",
                  PIN_SERVO_DOOR, servoDoor.attached(), DOOR_CLOSE_ANGLE, DOOR_OPEN_ANGLE,
                  DOOR_HOLD_MS, DOOR_SETTLE_MS);
    Serial.printf("Xung : %d..%d us (0..180 deg)\n", SERVO_MIN_US, SERVO_MAX_US);
}

static void printHelp() {
    Serial.println(
        "\nk : go 3 lan   o : go 1 lan   l : go 3 lan x10 chu ky\n"
        "d : mo-dong cua   z : go->REST   x : go->STRIKE   v : cua->MO   c : cua->DONG\n"
        "i : thong so   h : tro giup");
}

static void handleKey(char c) {
    switch (c) {
        case 'k': Serial.println("KNOCK x3");  doKnock(3); break;
        case 'o': Serial.println("KNOCK x1");  doKnock(1); break;
        case 'l':
            Serial.println("LOOP: 10 chu ky x 3 lan go (cach nhau 1s)...");
            for (int n = 1; n <= 10; n++) {
                Serial.printf(" -- chu ky %d/10\n", n);
                doKnock(3);
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            Serial.println("LOOP xong. Go co con dung REST khong?");
            break;
        case 'd': Serial.println("DOOR mo-dong"); doDoor(); break;
        case 'z': servoKnock.write(KNOCK_REST_ANGLE);   Serial.printf("Go -> REST %d\n", KNOCK_REST_ANGLE);     break;
        case 'x': servoKnock.write(KNOCK_STRIKE_ANGLE); Serial.printf("Go -> STRIKE %d\n", KNOCK_STRIKE_ANGLE); break;
        case 'v': servoDoor.write(DOOR_OPEN_ANGLE);     Serial.printf("Cua -> MO %d\n", DOOR_OPEN_ANGLE);      break;
        case 'c': servoDoor.write(DOOR_CLOSE_ANGLE);    Serial.printf("Cua -> DONG %d\n", DOOR_CLOSE_ANGLE);   break;
        case 'i': printInfo(); break;
        case 'h': case '?': printHelp(); break;
        default: break;   // \r \n và phím lạ: bỏ qua
    }
    while (Serial.available()) Serial.read();   // bỏ phím bấm dồn trong lúc đang chạy
}

void setup() {
    Serial.begin(115200);
    delay(300);
    Serial.println("\n=== TEST SERVO (logic production) ===");
    Serial.printf("Ly do khoi dong: %s\n", resetReasonName());

    // Y hệt đầu taskRealtime(): allocateTimer(0/1) rồi attach + về góc nghỉ/đóng.
    ESP32PWM::allocateTimer(0);
    ESP32PWM::allocateTimer(1);

    servoKnock.setPeriodHertz(50);
    servoKnock.attach(PIN_SERVO_KNOCK, SERVO_MIN_US, SERVO_MAX_US);
    servoKnock.write(KNOCK_REST_ANGLE);

    servoDoor.setPeriodHertz(50);
    servoDoor.attach(PIN_SERVO_DOOR, SERVO_MIN_US, SERVO_MAX_US);
    servoDoor.write(DOOR_CLOSE_ANGLE);

    printInfo();
    printHelp();
}

void loop() {
    while (Serial.available()) handleKey((char)Serial.read());
    vTaskDelay(pdMS_TO_TICKS(5));
}
