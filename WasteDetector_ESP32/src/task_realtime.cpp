// ============================================================================
// Core 1 (priority 2) — servo SG90/MG90S + motor GA25-370 + IR TCRT5000
// ============================================================================
// HOME = ngăn Thủy tinh. Sau khi xả, Core 1 TỰ đưa ống về HOME rồi đẩy event
// READY — Pi không phải ra lệnh, nhưng KHÔNG được nhận vật mới trước READY.

#include <Arduino.h>
#include <ESP32Servo.h>
#include "config.h"
#include "motion.h"
#include "tasks.h"

static Servo servoKnock;
static Servo servoDoor;

static inline void pushResponse(const char* event, int param) {
    Response_t resp = {};
    strncpy(resp.event, event, sizeof(resp.event) - 1);
    resp.param = param;
    xQueueSend(responseQueue, &resp, pdMS_TO_TICKS(10));
}

static void doKnock(int count) {
    const TickType_t period = pdMS_TO_TICKS(KNOCK_INTERVAL_MS);

    for (int i = 1; i <= count; i++) {
        TickType_t t0 = xTaskGetTickCount();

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

// Báo kết quả một lệnh quay: thành công → event kèm vị trí; thất bại → ERROR, và
// engine đang khóa thì luôn là MOTION_FAULT (Pi phải dừng hẳn), ngược lại `failCode`.
static void reportMotion(bool ok, const char* okEvent, ErrCode failCode) {
    if (ok) pushResponse(okEvent, motionPosition());
    else    pushResponse("ERROR", motionFaulted() ? ERR_MOTION_FAULT : failCode);
}

static void reportHome(bool ok) { reportMotion(ok, "READY", ERR_HOME_FAILED); }

// Closed-loop hoàn toàn: ISR phanh trên cạnh IR thật của đúng cảm biến đích.
// Rác Thủy tinh là trường hợp hợp lệ mà ống KHÔNG quay — ngăn xả chính là HOME.
static void doRotate(int target) {
    if (target < WASTE_PLASTIC || target > WASTE_METAL) {
        pushResponse("ERROR", ERR_INVALID_CMD);
        return;
    }
    reportMotion(motionRotateTo(target), "ROTATE_DONE", ERR_MOTOR_TIMEOUT);
}

// Xả rác rồi TỰ ĐƯA ỐNG VỀ HOME (Thủy tinh). Pi nhận DISCHARGE_DONE rồi đợi READY
// trước khi cho phép vật mới rơi vào ống. Tách làm 2 event để Pi không phải chờ cả quãng quay chỉ để biết cửa đã đóng.
static void doDischarge() {
    servoDoor.write(DOOR_OPEN_ANGLE);
    vTaskDelay(pdMS_TO_TICKS(DOOR_HOLD_MS));

    servoDoor.write(DOOR_CLOSE_ANGLE);
    vTaskDelay(pdMS_TO_TICKS(DOOR_SETTLE_MS));

    pushResponse("DISCHARGE_DONE", 0);
    reportHome(motionGoHome());
}

static void doGoHome() {
    reportHome(motionGoHome());
}

// Mở khóa FAULT theo lệnh người vận hành. Báo IR_STATUS TRƯỚC (lý do khóa + cảm biến
// nào đang báo) để Pi biết vì sao bị từ chối. Mở được thì ống đang ở HOME sẵn nên
// motionGoHome() không quay, chỉ xác nhận rồi báo READY.
static void doUnlock() {
    pushResponse("IR_STATUS", motionIrStatus());
    reportHome(motionOperatorUnlock() && motionGoHome());
}

// ---------------------------------------------------------------------------
// Nút điều khiển tay: DỪNG KHẨN / quay CW / quay CCW (xem config.h).
// Nút chưa lắp = chân INPUT_PULLUP luôn HIGH = không bao giờ kích hoạt.
// ---------------------------------------------------------------------------
struct Button { uint8_t pin; uint32_t lowSince; };
static Button btnStop = { PIN_BTN_STOP,    0 };
static Button btnCw   = { PIN_BTN_JOG_CW,  0 };
static Button btnCcw  = { PIN_BTN_JOG_CCW, 0 };

// Đang bấm = LOW liên tục ≥ BTN_DEBOUNCE_MS. Nhả thì nhận ngay (dừng là chiều an toàn).
static bool btnHeld(Button& b) {
    if (digitalRead(b.pin) != LOW) { b.lowSince = 0; return false; }
    const uint32_t now = millis();
    if (b.lowSince == 0) b.lowSince = now ? now : 1;
    return now - b.lowSince >= BTN_DEBOUNCE_MS;
}

// ---------------------------------------------------------------------------
// Điều khiển tay từ Pi (lệnh JOG/STOP). Core 0 ghi, Core 1 đọc.
// ---------------------------------------------------------------------------
static volatile int      remoteJogDir = JOG_NONE;
static volatile uint32_t remoteJogMs  = 0;
static volatile bool     remoteStop   = false;
static volatile uint32_t remoteStopMs = 0;

void remoteJogRequest(int dir) { remoteJogMs = millis(); remoteJogDir = dir; }

void remoteStopRequest() {
    remoteJogDir = JOG_NONE;
    remoteStopMs = millis();
    remoteStop   = true;
}

// Chiều Pi đang giữ, JOG_NONE nếu đã thả hoặc quá lâu không có lệnh lặp lại.
static int remoteJogHeld() {
    const uint32_t ms = remoteJogMs;    // đọc TRƯỚC millis(): Core 0 ghi xen giữa thì hiệu
                                        // thành số âm = số khổng lồ → hết hạn oan
    if (remoteJogDir != JOG_NONE && millis() - ms >= JOG_REMOTE_TIMEOUT_MS && ms == remoteJogMs)
        remoteJogDir = JOG_NONE;
    return remoteJogDir;
}

static bool remoteStopActive() {
    if (!remoteStop) return false;
    const uint32_t ms = remoteStopMs;   // đọc trước millis() — như trên
    if (millis() - ms >= STOP_REMOTE_HOLD_MS && ms == remoteStopMs) remoteStop = false;
    return remoteStop;
}

// Đăng ký cho motion.cpp: được gọi mỗi ~1-2ms trong MỌI lúc motor đang quay/dò.
static bool stopPressed() { return btnHeld(btnStop) || remoteStopActive(); }

// Giữ nút = quay, thả = dừng. KHÔNG dùng IR, KHÔNG có trần xoắn — chỉ để tháo
// xoắn dây khi FAULT hoặc nắn ống bằng tay. Tự dừng khi: thả nút, bấm DỪNG, hoặc
// quá MOTOR_JOG_MAX_MS. Không tự quay thêm sau khi thả (không có chuyển động bất ngờ).
static void doJog(int dir, Button& btn) {
    Serial.printf("[JOG] %s — giu nut de quay, tha de dung.\n", dir == MOTOR_DIR_CW ? "CW" : "CCW");
    motionJogStart(dir);
    const uint32_t t0 = millis();
    while (btnHeld(btn) && !btnHeld(btnStop) && millis() - t0 < MOTOR_JOG_MAX_MS)
        vTaskDelay(pdMS_TO_TICKS(5));
    motionJogStop();

    // Chờ NHẢ HẾT nút trước khi nhận thao tác mới: nút kẹt/chập GND thì máy đứng
    // yên (an toàn) chứ không tự jog lặp lại.
    while (digitalRead(btnCw.pin) == LOW || digitalRead(btnCcw.pin) == LOW ||
           digitalRead(btnStop.pin) == LOW)
        vTaskDelay(pdMS_TO_TICKS(MANUAL_POLL_MS));

    // Sau jog vị trí là CHƯA BIẾT. Đang FAULT mà ống nằm đúng trên Thủy tinh →
    // coi như đã tháo xoắn: mở khóa và báo READY (Pi chỉ gỡ chốt phía nó khi thấy
    // READY). Ngoài ra KHÔNG tự quay — lệnh ROTATE/HOME kế tiếp sẽ tự dò vị trí.
    if (motionFaulted() && motionUnlockIfAtHome()) reportHome(motionGoHome());
}

// Jog theo lệnh Pi — cùng luật với doJog (không IR, không trần xoắn), khác 2 chỗ:
// tự phanh khi mất lệnh lặp lại, và KHÔNG BAO GIỜ mở khóa FAULT: mất mạng lúc ống
// lướt qua Thủy tinh không phải là người xác nhận dây thẳng. Mở khóa bằng mo_khoa.py.
static void doRemoteJog(int dir) {
    motionJogStart(dir);
    pushResponse("JOG_START", dir);
    const uint32_t t0 = millis();
    bool limit = false, stopped = false;
    while (remoteJogHeld() == dir) {
        stopped = stopPressed();
        limit   = millis() - t0 >= MOTOR_JOG_MAX_MS;
        if (stopped || limit) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    motionJogStop();
    pushResponse("JOG_DONE", limit);
    // Bị DỪNG / chạm trần thì phải thả phím hẳn rồi mới được quay tiếp.
    if (stopped || limit)
        while (remoteJogHeld() != JOG_NONE) vTaskDelay(pdMS_TO_TICKS(MANUAL_POLL_MS));
}

// Gọi khi Core 1 rảnh. DỪNG ưu tiên hơn jog; bấm cả hai nút quay = bỏ qua.
static void pollManualButtons() {
    const bool cw  = btnHeld(btnCw);
    const bool ccw = btnHeld(btnCcw);
    if (stopPressed()) return;
    if (!cw && !ccw) {                      // nút tại máy ưu tiên hơn lệnh từ Pi
        const int dir = remoteJogHeld();
        if (dir != JOG_NONE) doRemoteJog(dir);
        return;
    }
    if (cw == ccw) return;
    doJog(cw ? MOTOR_DIR_CW : MOTOR_DIR_CCW, cw ? btnCw : btnCcw);
}

void taskRealtime(void* pvParameters) {
    ESP32PWM::allocateTimer(0);
    ESP32PWM::allocateTimer(1);

    pinMode(PIN_BTN_STOP,    INPUT_PULLUP);
    pinMode(PIN_BTN_JOG_CW,  INPUT_PULLUP);
    pinMode(PIN_BTN_JOG_CCW, INPUT_PULLUP);

    motionBegin();      // LEDC motor + pinMode/ISR cho 4 chân IR + đọc vị trí đầu
    motionSetAbortPoll(stopPressed);   // nút DỪNG hủy mọi lệnh quay, kể cả boot-home

    servoKnock.setPeriodHertz(50);
    servoKnock.attach(PIN_SERVO_KNOCK, SERVO_MIN_US, SERVO_MAX_US);
    servoKnock.write(KNOCK_REST_ANGLE);

    servoDoor.setPeriodHertz(50);
    servoDoor.attach(PIN_SERVO_DOOR, SERVO_MIN_US, SERVO_MAX_US);
    servoDoor.write(DOOR_CLOSE_ANGLE);

    // Tự về HOME NGAY KHI KHỞI ĐỘNG — không đợi lệnh đầu tiên từ Pi. Quan trọng
    // sau brownout/crash giữa chu kỳ: ống có thể đang đứng trên một ngăn khác.
    reportHome(motionHomeOnBoot());

    Command_t cmd;
    for (;;) {
        // Có timeout để rảnh thì quét nút tay; có lệnh thì xử lý như cũ.
        if (xQueueReceive(commandQueue, &cmd, pdMS_TO_TICKS(MANUAL_POLL_MS)) == pdTRUE) {
            if      (strcmp(cmd.cmd, "KNOCK")     == 0) doKnock(cmd.param);
            else if (strcmp(cmd.cmd, "ROTATE")    == 0) doRotate(cmd.param);
            else if (strcmp(cmd.cmd, "DISCHARGE") == 0) doDischarge();
            else if (strcmp(cmd.cmd, "HOME")      == 0) doGoHome();
            else if (strcmp(cmd.cmd, "UNLOCK")    == 0) doUnlock();
            else                                        pushResponse("ERROR", ERR_INVALID_CMD);
        } else {
            pollManualButtons();
        }
    }
}
