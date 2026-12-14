// ============================================================================
// Standalone HC-SR04 Test on ESP32 (PlatformIO / Arduino)
// Bám đúng logic đo, ngưỡng, chu kỳ và edge detection trong task_comms.cpp + config.h
// ============================================================================

#include <Arduino.h>

// Nếu có sẵn config.h của dự án thì dùng luôn các định nghĩa chân & thông số;
// nếu test ở project trống chưa có config.h thì fallback về giá trị mặc định của config.h.
#if __has_include("config.h")
#include "config.h"
#else
#define PIN_ULTRASONIC_TRIG     5
#define PIN_ULTRASONIC_ECHO     4
#define ULTRASONIC_DETECT_CM    17
#define ULTRASONIC_POLL_MS      100
#endif

static constexpr uint32_t ECHO_TIMEOUT_US = 30000;
static constexpr uint32_t LOG_INTERVAL_MS = 500; // in khoảng cách định kỳ để theo dõi trực quan

// Đúng logic measureDistanceCm() trong task_comms.cpp:
// trả về khoảng cách (cm) làm tròn kiểu int, hoặc -1 nếu timeout.
static int measureDistanceCm() {
    digitalWrite(PIN_ULTRASONIC_TRIG, LOW);
    delayMicroseconds(2);
    digitalWrite(PIN_ULTRASONIC_TRIG, HIGH);
    delayMicroseconds(10);
    digitalWrite(PIN_ULTRASONIC_TRIG, LOW);

    long duration = pulseIn(PIN_ULTRASONIC_ECHO, HIGH, ECHO_TIMEOUT_US);
    if (duration == 0) return -1;
    return (int)(duration * 0.0343f / 2.0f);
}

static void taskHcsr04CommsTest(void* pvParameters) {
    (void)pvParameters;

    pinMode(PIN_ULTRASONIC_TRIG, OUTPUT);
    pinMode(PIN_ULTRASONIC_ECHO, INPUT);
    digitalWrite(PIN_ULTRASONIC_TRIG, LOW);

    bool objectPresent = false;
    uint32_t lastPrintMs = 0;

    Serial.printf("[HC-SR04 TEST] TRIG=%d ECHO=%d | DETECT_CM=%d | POLL_MS=%d\n",
                  PIN_ULTRASONIC_TRIG, PIN_ULTRASONIC_ECHO,
                  ULTRASONIC_DETECT_CM, ULTRASONIC_POLL_MS);

    for (;;) {
        int dist = measureDistanceCm();
        bool detected = (dist > 0 && dist < ULTRASONIC_DETECT_CM);

        // Đúng logic chuyển trạng thái vật thể trong task_comms.cpp:
        if (detected && !objectPresent) {
            objectPresent = true;
            Serial.printf("[EVENT] OBJECT_DETECTED | distance=%d cm\n", dist);
        } else if (!detected && objectPresent) {
            objectPresent = false;
            Serial.printf("[EVENT] OBJECT_CLEARED  | distance=%d cm\n", dist);
        }

        const uint32_t now = millis();
        if (now - lastPrintMs >= LOG_INTERVAL_MS) {
            lastPrintMs = now;
            if (dist < 0) {
                Serial.printf("[RAW] dist=-1 (TIMEOUT) | detected=%d | objectPresent=%d\n",
                              detected ? 1 : 0, objectPresent ? 1 : 0);
            } else {
                Serial.printf("[RAW] dist=%d cm | detected=%d | objectPresent=%d\n",
                              dist, detected ? 1 : 0, objectPresent ? 1 : 0);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(ULTRASONIC_POLL_MS));
    }
}

void setup() {
    Serial.begin(115200);
    delay(300);

    // Chạy trên Core 1, priority 2 giống taskRealtime
    xTaskCreatePinnedToCore(
        taskHcsr04CommsTest,
        "HCSR04_CommsTest",
        4096,
        nullptr,
        2,
        nullptr,
        1
    );
}

void loop() {
    vTaskDelay(pdMS_TO_TICKS(1000));
}