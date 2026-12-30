#include <Arduino.h>
#include <Preferences.h>
#include "esp_timer.h"
#include "soc/gpio_reg.h"
#include "config.h"
#include "motion.h"

// TCRT5000 + LM393: DO xuống LOW khi gặp tấm phản quang.
static const bool IR_ACTIVE_LOW = true;

// ---------------------------------------------------------------- Hình học

#define IDX_NONE     (-1)
#define IDX_METAL    0
#define IDX_GLASS    2
#define IDX_PLASTIC  3

// Thứ tự VẬT LÝ quanh ống — nguồn sự thật duy nhất. Đổi thứ tự lắp: sửa bảng này.
// pos = mã loại rác, twistDeg = độ xoắn dây có dấu (gốc tại HOME), pin = chân IR,
// arriveMs = trễ tối đa sau cạnh IR trước khi phanh tại ngăn này (xem arriveBrake).
struct Station { int pos; int twistDeg; int pin; int arriveMs; };
static constexpr Station STATION[STATION_COUNT] = {
    { WASTE_METAL,   +180, PIN_IR_METAL,   MOTOR_ARRIVE_DELAY_LONG_MS },
    { WASTE_PAPER,    +90, PIN_IR_PAPER,   MOTOR_ARRIVE_DELAY_MS      },
    { WASTE_GLASS,      0, PIN_IR_GLASS,   MOTOR_ARRIVE_DELAY_LONG_MS },
    { WASTE_PLASTIC,  -90, PIN_IR_PLASTIC, MOTOR_ARRIVE_DELAY_LONG_MS },
};

// ISR đọc mức chân qua GPIO_IN1_REG — chỉ đúng cho GPIO >= 32.
static constexpr bool pinsReadableByIsr(int i) {
    return i >= STATION_COUNT || (STATION[i].pin >= 32 && pinsReadableByIsr(i + 1));
}
static_assert(pinsReadableByIsr(0), "ISR doc GPIO_IN1_REG nen 4 chan IR phai >= GPIO32");
static_assert(STATION_COUNT == IR_POSITION_COUNT, "Moi station co dung 1 cam bien");
static_assert(STATION[STATION_HOME_IDX].pos == HOME_POS && STATION_HOME_IDX == IDX_GLASS,
              "HOME phai la Thuy tinh");
static_assert(STATION[STATION_HOME_IDX].twistDeg == 0, "Goc xoan lay HOME lam goc 0");

// Bit của từng chân trong GPIO_IN1_REG — để trong DRAM cho ISR (bảng STATION nằm
// trong flash, ISR không được đọc khi cache đang tắt lúc ghi NVS).
static DRAM_ATTR const uint32_t STATION_BIT[STATION_COUNT] = {
    1u << (STATION[0].pin - 32), 1u << (STATION[1].pin - 32),
    1u << (STATION[2].pin - 32), 1u << (STATION[3].pin - 32),
};

// CW giảm chỉ số (về phía Kim loại), CCW tăng chỉ số (về phía Nhựa).
static int dirStep(int dir)  { return dir == MOTOR_DIR_CCW ? +1 : -1; }
static int dirSlot(int dir)  { return dir == MOTOR_DIR_CCW ? 1 : 0; }
static int dirOpp(int dir)   { return dir == MOTOR_DIR_CCW ? MOTOR_DIR_CW : MOTOR_DIR_CCW; }
static const char* dirName(int dir) { return dir == MOTOR_DIR_CW ? "CW" : "CCW"; }
static bool isEndpoint(int i) { return i == 0 || i == STATION_COUNT - 1; }

static int stationIdx(int pos) {
    for (int i = 0; i < STATION_COUNT; i++) if (STATION[i].pos == pos) return i;
    return IDX_NONE;
}

static const char* posName(int pos) {
    switch (pos) {
        case WASTE_PLASTIC: return "Nhua";
        case WASTE_GLASS:   return "Thuy tinh(HOME)";
        case WASTE_PAPER:   return "Giay";
        case WASTE_METAL:   return "Kim loai";
        default:            return "chua xac dinh";
    }
}
static const char* stName(int idx) {
    return posName(idx >= 0 ? STATION[idx].pos : WASTE_NONE);
}

// ---------------------------------------------------------------- ISR

#define IR_EVT_LEN 32
static volatile uint32_t evtHead = 0;               // bộ đếm đơn điệu
static volatile int8_t   evtIdx[IR_EVT_LEN];        // station của sự kiện
static volatile uint32_t evtUs[IR_EVT_LEN];         // thời điểm (µs, cắt 32 bit)
static volatile uint32_t irRejected = 0;
static volatile uint32_t irLastUs[STATION_COUNT];

static inline uint32_t nowUs() { return (uint32_t)esp_timer_get_time(); }

static void IRAM_ATTR irIsr(void* arg) {
    const int i = (int)(intptr_t)arg;

    // Đọc lại mức chân — nhiễu tạo cạnh chứ không giữ được mức.
    const bool low = (REG_READ(GPIO_IN1_REG) & STATION_BIT[i]) == 0;
    if (low != IR_ACTIVE_LOW) { irRejected++; return; }

    const uint32_t t = (uint32_t)esp_timer_get_time();
    if (t - irLastUs[i] < IR_DEBOUNCE_US) { irRejected++; return; }
    irLastUs[i] = t;

    // Ghi dữ liệu TRƯỚC, tăng bộ đếm SAU — task thấy head nào thì ô đó đã đủ.
    const uint32_t s = evtHead % IR_EVT_LEN;
    evtIdx[s] = (int8_t)i;
    evtUs[s]  = t;
    evtHead   = evtHead + 1;
}

// ---------------------------------------------------------------- NVS

struct NvState {
    uint8_t  ver;
    int8_t   lastIdx;     // station lần cuối đứng yên (IDX_NONE = không rõ)
    uint8_t  moving;      // 1 = motor đang chạy lệnh from→to thì mất điện/dừng
    int8_t   fromIdx;
    int8_t   toIdx;
    uint8_t  deadMask;    // bit i = cảm biến station i đã chết
    uint16_t tFirst[2];   // ms, [0]=CW [1]=CCW, 0 = chưa đo
    uint16_t tMid[2];
};
#define NV_VER 1

static Preferences prefs;
static bool    nvOk = false;
static NvState nv, nvSaved;

static void nvDefaults(NvState& s) {
    memset(&s, 0, sizeof s);
    s.ver = NV_VER;
    s.lastIdx = s.fromIdx = s.toIdx = IDX_NONE;
}

// Chỉ gọi khi motor ĐỨNG YÊN (xem mục (5) đầu file). Không đổi thì không ghi.
static void nvCommit() {
    if (!nvOk || memcmp(&nv, &nvSaved, sizeof nv) == 0) return;
    prefs.putBytes("st", &nv, sizeof nv);
    nvSaved = nv;
}

static void nvMarkMoving(int from, int to) {
    nv.moving = 1; nv.fromIdx = from; nv.toIdx = to;
    nvCommit();
}

static void nvMarkStopped(int idx) {
    nv.moving = 0; nv.lastIdx = idx; nv.fromIdx = nv.toIdx = IDX_NONE;
    nvCommit();
}

// Phía của ống theo gợi ý NVS: +1 = phía Kim loại, −1 = phía Nhựa, 0 = không rõ.
// Đang chạy lệnh thì xét CẢ hai đầu lệnh: vừa rời Kim loại về HOME mà mất điện,
// ống có thể vẫn còn lố qua tấm phản quang Kim loại (+185°).
static int hintSide() {
    if (!nv.moving) {
        if (nv.lastIdx == IDX_METAL)   return +1;
        if (nv.lastIdx == IDX_PLASTIC) return -1;
        return 0;
    }
    const bool m = nv.fromIdx == IDX_METAL   || nv.toIdx == IDX_METAL;
    const bool p = nv.fromIdx == IDX_PLASTIC || nv.toIdx == IDX_PLASTIC;
    if (m && p) return 0;   // Kim loại ↔ Nhựa (không còn lệnh nào đi thẳng như vậy): ống có thể ở bất cứ đâu trên cung
    return m ? +1 : p ? -1 : 0;
}

// Chiều dò khi không cảm biến nào bị che. Xem mục (5).
// Mặc định CW. Chỉ đổi sang CCW khi lệnh gần nhất dính tới Kim loại (đang đi
// tới Kim loại, đang từ Kim loại về, hoặc lần cuối đứng ở Kim loại): lố qua
// Kim loại là đã vào vùng cấm, dò CW tiếp sẽ ra Nhựa ở +270°. Mọi trường hợp
// khác CW đều an toàn và gặp IR gần nhất.
static int seekDir() {
    return hintSide() == +1 ? MOTOR_DIR_CCW : MOTOR_DIR_CW;
}

static void printHint() {
    if (nv.moving)
        Serial.printf("[NVS] Lan truoc bi ngat GIUA lenh quay %s -> %s.\n",
                      stName(nv.fromIdx), stName(nv.toIdx));
    else if (nv.lastIdx >= 0)
        Serial.printf("[NVS] Lan truoc dung yen tai %s.\n", stName(nv.lastIdx));
    else
        Serial.println("[NVS] Khong co goi y vi tri (lan dau / da xoa).");
}

// ---------------------------------------------------------------- State

static void printState();

static int  curIdx       = IDX_NONE;
static bool curEstimated = false;     // vị trí do canh giờ, không do cảm biến xác nhận

static bool        faultLatched = false;
static const char* faultWhy     = NULL;
static const char* volatile lastFaultWhy = NULL;   // giữ lại cả sau khi mở khóa — để báo cho Pi
static int         consecFail   = 0;
static char        faultBuf[96];          // lý do FAULT nạp lại từ NVS lúc boot

bool        motionFaulted()           { return faultLatched; }
int         motionPosition()          { return curIdx >= 0 ? STATION[curIdx].pos : WASTE_NONE; }

static bool isDead(int i) { return i >= 0 && (nv.deadMask & (1u << i)); }

// ---------------------------------------------------------------- Dừng khẩn

static bool (*abortPoll)() = NULL;
static bool estop   = false;
static int  opDepth = 0;

void motionSetAbortPoll(bool (*fn)()) { abortPoll = fn; }

// Mỗi hàm public bọc một Op. Cờ dừng khẩn chỉ xóa khi bắt đầu thao tác NGOÀI
// CÙNG — nhờ vậy GoHome → RotateTo lồng nhau vẫn thấy cờ của nhau.
struct Op {
    Op()  { if (opDepth++ == 0) estop = false; }
    ~Op() { opDepth--; }
};

static bool aborted() {
    if (!estop && abortPoll && abortPoll()) {
        estop = true;
        Serial.println("\n[DUNG KHAN] Da nhan lenh dung!");
    }
    return estop;
}

// Delay có kiểm tra dừng khẩn. true = bị dừng.
static bool waitMs(uint32_t ms) {
    uint32_t t0 = millis();
    while (millis() - t0 < ms) {
        if (aborted()) return true;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return aborted();
}

// ---------------------------------------------------------------- Motor

static uint32_t lastStopMs = 0;
static bool     motorRan   = false;

static void motorGo(int dir) {
    bool a = (dir == MOTOR_DIR_CW) != (bool)MOTOR_DIR_INVERTED;   // XOR
    ledcWrite(MOTOR_LEDC_CH_IN1, a ? MOTOR_SPEED : 0);
    ledcWrite(MOTOR_LEDC_CH_IN2, a ? 0 : MOTOR_SPEED);
    motorRan = true;
}

static void motorCoast() {
    ledcWrite(MOTOR_LEDC_CH_IN1, 0);
    ledcWrite(MOTOR_LEDC_CH_IN2, 0);
}

static void motorBrake() {
    ledcWrite(MOTOR_LEDC_CH_IN1, MOTOR_DUTY_MAX);
    ledcWrite(MOTOR_LEDC_CH_IN2, MOTOR_DUTY_MAX);
    vTaskDelay(pdMS_TO_TICKS(MOTOR_BRAKE_MS));
    motorCoast();
    lastStopMs = millis();
}

// Rotor phải đứng hẳn trước khi chạy lại — đảo chiều lúc còn quay thì back-EMF
// cộng vào 12V, sụt rail chung, ESP32 có thể brownout.
static void waitDeadtime() {
    if (!motorRan) return;
    uint32_t d = millis() - lastStopMs;
    if (d < MOTOR_DEADTIME_MS) vTaskDelay(pdMS_TO_TICKS(MOTOR_DEADTIME_MS - d));
}

// ---------------------------------------------------------------- IR đọc mức

static bool irRaw(int i) {
    bool low = digitalRead(STATION[i].pin) == LOW;
    return IR_ACTIVE_LOW ? low : !low;
}

// Đọc nhanh 3 lần liên tiếp, không delay — dùng được khi motor đang chạy.
static bool coveredNow(int i) { return irRaw(i) && irRaw(i) && irRaw(i); }

// Mặt nạ các cảm biến SỐNG đang bị che, gộp (OR) qua IR_STABLE_SAMPLES mẫu.
// Gộp OR vì ống đậu ngay rìa tấm phản quang thì DO rung — rung vẫn là "đang ở đó".
// withDead = true: tính cả cảm biến đã bị đánh dấu chết.
static uint8_t irMask(bool withDead = false) {
    uint8_t m = 0;
    for (int n = 0; n < IR_STABLE_SAMPLES; n++) {
        for (int i = 0; i < STATION_COUNT; i++)
            if ((withDead || !isDead(i)) && irRaw(i)) m |= (1u << i);
        vTaskDelay(pdMS_TO_TICKS(IR_STABLE_INTERVAL_MS));
    }
    return m;
}

#define MASK_MULTI (-2)
static int maskIdx(uint8_t m) {
    if (m == 0) return IDX_NONE;
    if (m & (m - 1)) return MASK_MULTI;
    for (int i = 0; i < STATION_COUNT; i++) if (m == (1u << i)) return i;
    return MASK_MULTI;
}

static void printIrDump() {
    Serial.print("  [IR] ");
    for (int i = 0; i < STATION_COUNT; i++) {
        Serial.printf("%s(GPIO%d)=%d%s%s | ", stName(i), STATION[i].pin,
                      digitalRead(STATION[i].pin), irRaw(i) ? "*" : " ",
                      isDead(i) ? "[CHET]" : "");
    }
    Serial.printf("su kien=%u  canh bi loai=%u\n", (unsigned)evtHead, (unsigned)irRejected);
}

// ---------------------------------------------------------------- Bảo vệ

static void latchFault(const char* why) {
    motorBrake();
    // Lưu chốt qua mất điện: reset nguồn KHÔNG được là lối gỡ FAULT, vì một IR
    // không cho biết độ xoắn (xem mục (5)). Key riêng, không đụng NvState.
    // Motor vừa phanh xong ở trên nên ghi flash lúc này là an toàn.
    if (!faultLatched && nvOk) prefs.putString("fault", why);
    faultLatched = true;
    faultWhy     = why;
    lastFaultWhy = why;
    Serial.println("");
    Serial.println("############################################################");
    Serial.printf ("# [FAULT] HE THONG DA KHOA: %s\n", why);
    Serial.println("# Moi lenh quay/ve HOME se bi TU CHOI.");
    Serial.println("#   1. Kiem tra day cap — co bi xoan qua muc khong?");
    Serial.println("#   2. Giu nut JOG CW/CCW (hoac quay TAY) dua ong ve ngan Thuy tinh,");
    Serial.println("#      day phai THANG hoan toan khi ong dung o do.");
    Serial.println("#   3. Tha nut khi ong dung tren Thuy tinh -> tu mo khoa (hoac reset nguon).");
    Serial.println("#   Chot duoc luu NVS: reset nguon o ngan khac van KHOA.");
    Serial.println("############################################################");
}

static void noteFailure(const char* why, bool severe) {
    if (severe) { latchFault(why); return; }
    if (faultLatched) return;
    Serial.printf("  [BAO VE] Loi: %s\n", why);
    consecFail++;
    Serial.printf("  [BAO VE] Lan loi thu %d/%d lien tiep.\n", consecFail, MOTION_MAX_CONSEC_FAIL);
    if (consecFail >= MOTION_MAX_CONSEC_FAIL) latchFault(why);
}

static void noteSuccess() { consecFail = 0; }

// Đánh dấu cảm biến chết. KHÔNG ghi NVS ở đây — có thể đang chạy motor; điểm
// dừng kế tiếp sẽ ghi. Trả về false nếu đây là cái chết THỨ HAI (đã chốt FAULT).
static bool markDead(int i, const char* how) {
    if (isDead(i)) return true;
    Serial.println("");
    Serial.println("!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!");
    Serial.printf ("!! [IR HONG] Cam bien %s (GPIO%d): %s\n", stName(i), STATION[i].pin, how);
    if (nv.deadMask) {
        Serial.println("!! Da co mot cam bien chet khac — KHONG du moc de canh gio.");
        Serial.println("!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!");
        latchFault("hai cam bien IR hong — khong con du moc de dinh vi");
        return false;
    }
    nv.deadMask |= (1u << i);
    Serial.println("!! Chuyen sang CHE DO SUY GIAM: doan toi cam bien nay se CANH GIO");
    Serial.println("!! tu canh IR song gan nhat. Sua cam bien; danh dau tu go khi cam bien len canh dung cho.");
    Serial.println("!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!");
    return true;
}

static void reviveSensor(int i) {
    if (!isDead(i)) return;
    nv.deadMask &= ~(1u << i);
    Serial.printf("  [IR] Cam bien %s vua len canh dung cho — con song, go danh dau CHET.\n", stName(i));
}

// ---------------------------------------------------------------- Đo thời gian

static void learn(uint16_t& slot, uint32_t ms, const char* what) {
    if (ms < 50 || ms > 20000) return;
    if (slot == 0) { slot = (uint16_t)ms; return; }
    if (ms * 2 < slot || ms > 2u * slot) {
        Serial.printf("  [DO] Bo mau %s=%ums (lech xa gia tri %ums).\n", what, (unsigned)ms, slot);
        return;
    }
    slot = (uint16_t)((int32_t)slot + ((int32_t)ms - (int32_t)slot) / (1 << MOTION_EMA_SHIFT));
}

// ---------------------------------------------------------------- Chờ cạnh

#define W_TIMEOUT (-10)
#define W_ABORT   (-11)

// Chờ sự kiện IR kế tiếp (bỏ qua cạnh rung của `ignoreIdx`). Hết `limitUs`
// tính từ `refUs` → W_TIMEOUT. Có kiểm tra dừng khẩn mỗi 1ms.
static int waitEdge(uint32_t& seen, uint32_t refUs, uint32_t limitUs, int ignoreIdx, uint32_t& tE) {
    for (;;) {
        while (seen != evtHead) {
            const uint32_t s = seen % IR_EVT_LEN;
            const int e = evtIdx[s];
            const uint32_t t = evtUs[s];
            seen++;
            if (e == ignoreIdx) continue;
            tE = t;
            return e;
        }
        if (aborted()) return W_ABORT;
        if (nowUs() - refUs >= limitUs) return W_TIMEOUT;
        vTaskDelay(1);
    }
}

// ---------------------------------------------------------------- Dừng / đồng bộ lại

// Sau khi đã phanh vì lý do bất thường: đọc lại IR, đồng bộ vị trí, ghi NVS.
// Không thấy cảm biến nào → vị trí CHƯA BIẾT, NVS giữ nguyên gợi ý "đang đi".
static void resync() {
    vTaskDelay(pdMS_TO_TICKS(MOTOR_SETTLE_MS));
    int idx = maskIdx(irMask());
    curEstimated = false;
    if (idx >= 0) { curIdx = idx; nvMarkStopped(idx); }
    else          { curIdx = IDX_NONE; nvCommit(); }
}

static void abortStop() {
    motorBrake();
    resync();
    Serial.printf("[DUNG KHAN] Da phanh. Vi tri: %s\n", stName(curIdx));
}

// Gặp cạnh của một cảm biến không phải station kế tiếp. Motor đã phanh.
static bool sequenceError(int got, int want, int dir);

// Tới đích: chạy thêm tối đa MOTOR_ARRIVE_DELAY_MS rồi phanh — chỉ khi IR của
// chính đích `to` vẫn báo CÓ VẬT. Ra khỏi tấm phản quang (hoặc IR rung) là phanh
// ngay, chờ đứng rồi đọc lại; vẫn không thấy thì quay ngược MỘT lần tìm lại tấm.
// false = dừng khẩn / không tìm lại được (đã phanh + đồng bộ lại), caller trả MV_FAIL.
static bool arriveBrake(int to, int dir) {
    const uint32_t maxMs = (uint32_t)STATION[to].arriveMs;
    const uint32_t t0 = millis();
    uint32_t extra = 0;
    while ((extra = millis() - t0) < maxMs) {
        if (aborted()) { abortStop(); return false; }
        if (!coveredNow(to)) break;
        vTaskDelay(1);
    }
    if (maxMs > 0)
        Serial.printf("  [DEN] %s: chay them %ums/%ums truoc khi phanh%s\n", stName(to), (unsigned)extra,
                      (unsigned)maxMs, extra < maxMs ? " (IR het bao co vat — phanh som)" : "");
    motorBrake();
    if (extra >= maxMs) return true;

    // irMask(true): đích có thể đang mang dấu "chết", caller gỡ dấu SAU hàm này.
    vTaskDelay(pdMS_TO_TICKS(MOTOR_SETTLE_MS));
    if (irMask(true) & (1u << to)) return true;      // IR chỉ chớp, ống vẫn trên tấm

    // Thấy lại tấm thì chạy thêm MOTOR_BACK_PASS_PCT % thời gian vừa đi qua nó (extra)
    // → dừng trong lòng tấm. Chạy thêm đủ arriveMs thì lại lố ra mép bên kia: tấm vốn hẹp hơn ngần đó.
    // KHÔNG ghi NVS: gợi ý "đang đi tới đích" của lệnh gốc vẫn đúng nếu mất điện lúc này.
    const int rev = dirOpp(dir);
    const uint32_t passMs = extra * MOTOR_BACK_PASS_PCT / 100u;
    Serial.printf("  [LUI] Mat IR %s — quay nguoc %s toi da %ums de tim lai.\n",
                  stName(to), dirName(rev), (unsigned)MOTOR_BACK_SEEK_MS);
    waitDeadtime();
    uint32_t seen = evtHead;
    motorGo(rev);
    uint32_t refUs = nowUs(), limitMs = MOTOR_BACK_SEEK_MS, tE;
    int ignoreIdx = IDX_NONE;
    for (;;) {
        int e = waitEdge(seen, refUs, limitMs * 1000u, ignoreIdx, tE);
        if (e == W_ABORT)   { abortStop(); return false; }
        if (e == W_TIMEOUT) break;
        if (e == to) {
            Serial.printf("  [LUI] Thay lai %s sau %ums, chay them %ums roi phanh.\n",
                          stName(to), (unsigned)((tE - refUs) / 1000u), (unsigned)passMs);
            ignoreIdx = to; refUs = tE; limitMs = passMs;
            continue;
        }
        if (isDead(e)) continue;
        motorBrake();
        return sequenceError(e, to, rev);
    }
    motorBrake();
    vTaskDelay(pdMS_TO_TICKS(MOTOR_SETTLE_MS));
    if (irMask(true) & (1u << to)) return true;
    resync();
    printIrDump();
    noteFailure("mat cam bien dich, da quay nguoc ma khong dung lai duoc tren tam phan quang", false);
    return false;
}

// Có phải cặp "đi về đầu mút này mà lại thấy đầu mút kia" — tức đã vòng qua
// vùng cấm Kim loại↔Nhựa?
static bool wrapPair(int want, int got) {
    return (want == IDX_METAL && got == IDX_PLASTIC) || (want == IDX_PLASTIC && got == IDX_METAL);
}

// Đã phanh để dừng tại `to`. Đọc lại IR, xác nhận, ghi NVS.
static bool finishAt(int to, int dir, bool timed) {
    vTaskDelay(pdMS_TO_TICKS(MOTOR_SETTLE_MS));
    uint8_t m  = irMask();
    int    idx = maskIdx(m);

    if (idx == IDX_NONE || idx == to) {
        if (idx == IDX_NONE && !timed)
            Serial.println("  [CANH BAO] Da phanh tren canh IR nhung ong troi khoi tam phan quang —"
                           " tam qua hep hoac phanh yeu.");
        curIdx = to;
        curEstimated = timed;
        nvMarkStopped(to);
        return true;
    }
    if (idx == MASK_MULTI) {
        printIrDump();
        curIdx = IDX_NONE;
        nvCommit();
        noteFailure("nhieu cam bien cung bao CO VAT khi dung yen", true);
        return false;
    }
    curIdx = idx;
    curEstimated = false;
    nvMarkStopped(idx);
    if (wrapPair(to, idx)) {
        noteFailure("dung o dau mut ben kia — da vuot vung cam Kim loai<->Nhua", true);
        return false;
    }
    const bool ahead = (idx - to) * dirStep(dir) > 0;
    Serial.printf("  [TROI] Dung o %s thay vi %s (%s).\n", stName(idx), stName(to),
                  ahead ? "quan tinh vuot — giam MOTOR_SPEED / tang MOTOR_BRAKE_MS" : "nguoc huong di");
    noteFailure("dung sai ngan sau khi phanh", false);
    return false;
}

// Gặp cạnh của một cảm biến không phải station kế tiếp. Motor đã phanh.
static bool sequenceError(int got, int want, int dir) {
    Serial.printf("[ERROR] Sai thu tu: dang di %s, cho %s nhung gap %s.\n",
                  dirName(dir), stName(want), stName(got));
    Serial.println("        Ong quay NGUOC huong -> dat MOTOR_DIR_INVERTED = 1 (hoac dao 2 day motor).");
    Serial.println("        Ong quay DUNG huong  -> tam phan quang lech / bien tro LM393 sai nguong.");
    resync();
    if (curIdx == IDX_NONE) { curIdx = got; nvMarkStopped(got); }
    printIrDump();
    noteFailure("cam bien vuot qua khong dung thu tu", wrapPair(want, got));
    return false;
}

// ---------------------------------------------------------------- Quay

enum MoveResult { MV_OK, MV_FAIL, MV_RETRY };

// Lỡ cạnh ĐÍCH `k` (cảm biến được cho là sống). Motor đã phanh. `cur` là cảm
// biến sống vừa đi qua (hoặc xuất phát). Xem mục (4b).
static MoveResult recoverMissedTarget(int cur, int k, int dir) {
    const int ds = dirSlot(dir);
    vTaskDelay(pdMS_TO_TICKS(MOTOR_SETTLE_MS));
    int idx = maskIdx(irMask());

    if (idx == MASK_MULTI) {
        resync();
        noteFailure("nhieu cam bien cung bao CO VAT", true);
        return MV_FAIL;
    }
    if (idx >= 0) {
        curIdx = idx; curEstimated = false; nvMarkStopped(idx);
        if (idx == k) {
            Serial.printf("  [IR] Khong bat duoc canh %s nhung muc chan dang CO VAT — coi nhu da toi.\n", stName(k));
            return MV_OK;
        }
        if (idx == cur) {
            Serial.printf("[ERROR] Ong KHONG roi khoi %s — ket co khi hoac motor khong quay.\n", stName(cur));
            Serial.println("        1. 12V da vao terminal POWER cua DRV8871 chua? GND chung voi ESP32?");
            Serial.println("        2. MOTOR_SPEED du thang ma sat tinh khi da lap ong chua?");
            printIrDump();
            noteFailure("ong khong roi khoi vi tri xuat phat", false);
            return MV_FAIL;
        }
        noteFailure("dung o ngan khong mong doi sau khi lo canh", wrapPair(k, idx));
        return MV_FAIL;
    }

    // Không cảm biến nào bị che: ống ở đâu đó quanh `k`. Lùi về `cur` để phân xử.
    if (isDead(cur)) {
        curIdx = IDX_NONE; nvCommit();
        latchFault("lo canh dich khi moc xuat phat cung la cam bien chet — mat vi tri");
        return MV_FAIL;
    }
    const int      rev = dirOpp(dir);
    const uint16_t ref = nv.tFirst[dirSlot(rev)] ? nv.tFirst[dirSlot(rev)] : nv.tFirst[ds];
    const uint32_t limitMs = (ref ? 2u * ref : (uint32_t)SEEK_BLIND_MS) + MOTOR_START_LATENCY_MS;

    Serial.printf("[KIEM CHUNG] Lo canh %s. Lui %s ve %s de phan biet KET hay IR CHET (toi da %ums)...\n",
                  stName(k), dirName(rev), stName(cur), (unsigned)limitMs);

    // KHÔNG ghi lại NVS: giữ gợi ý của lệnh gốc (cur → đích). Mất điện lúc
    // đang lùi sau khi đã lố qua Kim loại thì gợi ý "đang tới Kim loại" mới
    // khiến lần boot sau dò CCW — ghi đè thành "đang về Giấy" sẽ dò CW.
    waitDeadtime();
    uint32_t seen = evtHead;
    motorGo(rev);
    const uint32_t t0 = nowUs();
    uint32_t tE = t0;

    for (;;) {
        int e = waitEdge(seen, t0, limitMs * 1000u, IDX_NONE, tE);
        if (e == W_ABORT)   { abortStop(); return MV_FAIL; }
        if (e == W_TIMEOUT) {
            motorBrake(); resync();
            latchFault("lui kiem chung khong gap lai cam bien vua di qua — mat vi tri");
            return MV_FAIL;
        }
        if (isDead(e)) continue;
        if (e == cur) break;
        if (e == k) {
            // Đích lên cạnh khi tiếp cận từ phía bên kia → nó sống, và ống đang ở đích.
            motorBrake();
            Serial.printf("  [IR] %s chi bat canh khi di NGUOC chieu — kiem tra tam phan quang lech tam.\n", stName(k));
            return finishAt(k, rev, false) ? MV_OK : MV_FAIL;
        }
        motorBrake();
        return sequenceError(e, cur, rev) ? MV_OK : MV_FAIL;
    }
    motorBrake();
    const uint32_t backMs = (tE - t0) / 1000u;
    if (!finishAt(cur, rev, false)) return MV_FAIL;

    Serial.printf("  [KIEM CHUNG] Lui mat %ums (t90 tham chieu %ums).\n", (unsigned)backMs, ref);
    if (!ref) {
        noteFailure("chua co so do t90 — khong phan biet duoc KET hay IR CHET (chua quay du chang de hoc thoi gian)", false);
        return MV_FAIL;
    }
    if (backMs * 100u >= (uint32_t)ref * MOTION_PROBE_MIN_PCT) {
        bool ok = markDead(k, "ong da quay QUA vi tri nay ma khong co canh IR");
        nvCommit();
        return ok ? MV_RETRY : MV_FAIL;
    }
    Serial.printf("[ERROR] Ong bi KET giua %s va %s (lui chi mat %ums).\n", stName(cur), stName(k), (unsigned)backMs);
    noteFailure("ong bi ket giua duong", false);
    return MV_FAIL;
}

// Quay từ station đã biết `from` tới `to`. Xem mục (1)-(4) đầu file.
static MoveResult runMove(int from, int to) {
    const int dir  = (to > from) ? MOTOR_DIR_CCW : MOTOR_DIR_CW;
    const int step = dirStep(dir);
    const int ds   = dirSlot(dir);

    Serial.printf("[ROTATE] %s (%+d do) -> %s (%+d do) | %s, %d doan%s\n",
                  stName(from), STATION[from].twistDeg, stName(to), STATION[to].twistDeg,
                  dirName(dir), abs(to - from), nv.deadMask ? " | CHE DO SUY GIAM" : "");

    nvMarkMoving(from, to);
    waitDeadtime();

    uint32_t seen = evtHead;
    const bool startCovered = !isDead(from) && !curEstimated;
    motorGo(dir);
    const uint32_t t0 = nowUs();

    int      cur        = from;
    uint32_t refUs      = t0;
    bool     refIsStart = true;
    bool     refReal    = startCovered;   // mốc đáng tin để đo thời gian?

    while (cur != to) {
        int nxt  = cur + step;
        int nSeg = 1;
        if (isDead(nxt) && nxt != to) { nxt += step; nSeg = 2; }   // bỏ qua IR chết giữa đường

        const uint16_t tA = refIsStart ? nv.tFirst[ds] : nv.tMid[ds];
        const uint16_t tB = nv.tMid[ds];

        // ---- Đích đã chết → phanh theo giờ, tính từ cạnh sống ngay trước nó.
        if (isDead(nxt)) {
            if (!tA) {
                motorBrake(); resync();
                noteFailure("IR dich da chet ma chua co so do thoi gian — khong canh gio duoc", false);
                return MV_FAIL;
            }
            const uint32_t runMs = isEndpoint(nxt) ? (uint32_t)tA * MOTION_ENDPOINT_PCT / 100u : tA;
            Serial.printf("  [CANH GIO] %s da chet — phanh sau %ums tinh tu %s.\n",
                          stName(nxt), (unsigned)runMs, refIsStart ? "luc khoi dong" : "canh truoc");
            for (;;) {
                uint32_t tE;
                int e = waitEdge(seen, refUs, runMs * 1000u, cur, tE);
                if (e == W_ABORT)   { abortStop(); return MV_FAIL; }
                if (e == W_TIMEOUT) break;
                if (e == nxt) {                      // IR "chết" lại lên cạnh đúng chỗ
                    if (!arriveBrake(nxt, dir)) return MV_FAIL;
                    reviveSensor(nxt);
                    return finishAt(to, dir, false) ? MV_OK : MV_FAIL;
                }
                if (isDead(e)) continue;
                motorBrake();
                return sequenceError(e, nxt, dir) ? MV_OK : MV_FAIL;
            }
            motorBrake();
            return finishAt(to, dir, true) ? MV_OK : MV_FAIL;
        }

        // ---- Chờ cạnh của station SỐNG kế tiếp.
        uint32_t expMs   = (tA && (nSeg == 1 || tB)) ? (uint32_t)tA + (nSeg == 2 ? tB : 0) : 0;
        uint32_t limitMs = (expMs ? expMs * MOTION_MISS_PCT / 100u : (uint32_t)SEEK_BLIND_MS * nSeg)
                         + MOTOR_START_LATENCY_MS;
        int      skipCand = IDX_NONE;   // station nghi chết, đang cho chạy tiếp để kiểm chứng

        for (;;) {
            uint32_t tE;
            int e = waitEdge(seen, refUs, limitMs * 1000u, cur, tE);
            if (e == W_ABORT) { abortStop(); return MV_FAIL; }

            if (e == W_TIMEOUT) {
                // (4a) Lỡ cạnh GIỮA đường: cho chạy tiếp một đoạn, xem station sau có tới đúng giờ không.
                if (skipCand == IDX_NONE && nSeg == 1 && nxt != to && expMs && tB && !nv.deadMask) {
                    skipCand = nxt;
                    nxt     += step;
                    nSeg     = 2;
                    limitMs  = (expMs + tB) * MOTION_MISS_PCT / 100u;
                    Serial.printf("  [?] Lo canh %s — chay tiep toi %s de kiem chung...\n",
                                  stName(skipCand), stName(nxt));
                    continue;
                }
                motorBrake();
                if (skipCand != IDX_NONE) {
                    resync();
                    latchFault("lo 2 canh IR lien tiep — khong con biet vi tri");
                    return MV_FAIL;
                }
                if (nxt == to && nSeg == 1) return recoverMissedTarget(cur, nxt, dir);
                resync();
                noteFailure("het gio ma chua gap cam bien ke tiep", false);
                return MV_FAIL;
            }

            if (e == nxt) {
                if (skipCand != IDX_NONE) {
                    if (!markDead(skipCand, "ong van quay (station sau toi dung gio) nhung khong co canh IR")) {
                        resync(); return MV_FAIL;
                    }
                } else if (nSeg == 1 && refReal) {
                    const uint32_t ms = (tE - refUs) / 1000u;
                    if (refIsStart) learn(nv.tFirst[ds], ms, "tFirst");
                    else            learn(nv.tMid[ds],   ms, "tMid");
                }
                if (nxt == to && !arriveBrake(nxt, dir)) return MV_FAIL;   // phanh TRƯỚC, kiểm tra sau
                // (4c) Cảm biến xuất phát vẫn báo CÓ VẬT khi đã tới station kế → kẹt mức thấp.
                if (refIsStart && startCovered && coveredNow(from)) {
                    if (!markDead(from, "van bao CO VAT khi ong da quay sang ngan ke (ket muc thap)")) {
                        if (nxt != to) motorBrake();
                        resync(); return MV_FAIL;
                    }
                }
                Serial.printf("  [IR] %s sau %ums\n", stName(nxt), (unsigned)((tE - refUs) / 1000u));
                cur = nxt; refUs = tE; refIsStart = false; refReal = true;
                if (cur == to) return finishAt(to, dir, false) ? MV_OK : MV_FAIL;
                break;
            }
            if (e == skipCand) {                     // cạnh trễ nhưng có thật: ống chỉ chạy chậm
                Serial.printf("  [IR] %s toi TRE (%ums) — ong chay cham, khong phai IR chet.\n",
                              stName(e), (unsigned)((tE - refUs) / 1000u));
                cur = e; refUs = tE; refIsStart = false; refReal = true;
                if (cur == to) {
                    if (!arriveBrake(cur, dir)) return MV_FAIL;
                    return finishAt(to, dir, false) ? MV_OK : MV_FAIL;
                }
                break;
            }
            if (isDead(e)) {
                if (nSeg == 2 && skipCand == IDX_NONE && e == cur + step) {   // IR chết giữa đường sống lại
                    reviveSensor(e);
                    cur = e; refUs = tE; refIsStart = false; refReal = true;
                    break;
                }
                continue;
            }
            motorBrake();
            return sequenceError(e, nxt, dir) ? MV_OK : MV_FAIL;
        }
    }
    return MV_OK;
}

// ---------------------------------------------------------------- Định vị

// Vị trí vừa xác định có mâu thuẫn với gợi ý NVS không? `dir` = chiều đã dò,
// −1 nếu đọc được ngay (không dò). Trả về lý do nếu đáng ngờ. Xem mục (5).
static const char* landingSuspicious(int idx, int dir) {
    const int side = hintSide();
    if (dir == MOTOR_DIR_CW && idx == IDX_PLASTIC && side != -1)
        return "do CW gap Nhua truoc tien — ong di ra tu vung cam, co the dang xoan +270 do";
    if (dir == MOTOR_DIR_CCW && idx == IDX_METAL && side != +1)
        return "do CCW gap Kim loai truoc tien — ong di ra tu vung cam, co the dang xoan -180 do";
    if (dir < 0 && idx == IDX_PLASTIC && side == +1)
        return "dang o Nhua trong khi NVS ghi ong o phia Kim loai — co the dang xoan +270 do";
    if (dir < 0 && idx == IDX_METAL && side == -1)
        return "dang o Kim loai trong khi NVS ghi ong o phia Nhua — co the dang xoan -180 do";
    return NULL;
}

// Không cảm biến nào bị che: quay theo `dir` tới cảm biến sống đầu tiên.
static bool seekMove(int dir, bool useHint) {
    const int      ds = dirSlot(dir);
    const uint16_t tA = nv.tFirst[ds];
    uint32_t limitMs  = (tA ? (uint32_t)tA * MOTION_MISS_PCT / 100u : (uint32_t)SEEK_BLIND_MS)
                      + MOTOR_START_LATENCY_MS;
    if (nv.deadMask && tA) limitMs += nv.tMid[ds] ? nv.tMid[ds] : tA;   // có thể phải vượt 1 IR chết

    Serial.printf("[SEEK] Khong IR nao bi che — do theo %s, toi da %ums.\n", dirName(dir), (unsigned)limitMs);

    // KHÔNG ghi NVS ở đây: mất điện giữa lúc dò thì lần sau vẫn phải dò theo
    // đúng gợi ý cũ.
    waitDeadtime();
    uint32_t seen = evtHead;
    motorGo(dir);
    const uint32_t t0 = nowUs();
    int idx = IDX_NONE;

    for (;;) {
        uint32_t tE;
        int e = waitEdge(seen, t0, limitMs * 1000u, IDX_NONE, tE);
        if (e == W_ABORT) { abortStop(); return false; }
        if (e == W_TIMEOUT) break;
        if (isDead(e)) continue;
        idx = e;
        break;
    }
    motorBrake();
    vTaskDelay(pdMS_TO_TICKS(MOTOR_SETTLE_MS));

    int now = maskIdx(irMask());
    if (now == MASK_MULTI) {
        curIdx = IDX_NONE;
        noteFailure("nhieu cam bien cung bao CO VAT", true);
        return false;
    }
    if (now >= 0) idx = now;   // trôi sang station kế, hoặc cạnh bị lỡ nhưng mức có
    if (idx < 0) {
        curIdx = IDX_NONE;
        Serial.println("[SEEK] KHONG gap cam bien nao. Ong khong quay, hoac IR tren doan nay deu hong.");
        printIrDump();
        noteFailure("do vi tri khong gap cam bien nao", false);
        return false;
    }
    if (useHint) {
        if (const char* why = landingSuspicious(idx, dir)) {
            curIdx = IDX_NONE;
            Serial.printf("[SEEK] Dung o %s nhung vi tri MO HO.\n", stName(idx));
            latchFault(why);
            return false;
        }
    }
    curIdx = idx; curEstimated = false;
    nvMarkStopped(idx);
    Serial.printf("[SEEK] Tim thay %s.\n", stName(idx));
    return true;
}

// Xác định vị trí. useHint = false khi người vận hành đã xác nhận dây thẳng (motionUnlockIfAtHome).
static bool locate(bool useHint) {
    uint8_t m  = irMask();
    int    idx = maskIdx(m);

    if (idx == MASK_MULTI) {
        printIrDump();
        curIdx = IDX_NONE;
        noteFailure("nhieu cam bien cung bao CO VAT khi dung yen — chap/lech tam phan quang", true);
        return false;
    }
    if (idx >= 0) {
        if (useHint) {
            if (const char* why = landingSuspicious(idx, -1)) {
                curIdx = IDX_NONE;
                latchFault(why);
                return false;
            }
        }
        curIdx = idx; curEstimated = false;
        nvMarkStopped(idx);
        Serial.printf("[VI TRI] Dang o %s.\n", stName(idx));
        return true;
    }
    return seekMove(useHint ? seekDir() : MOTOR_DIR_CW, useHint);
}

// ---------------------------------------------------------------- API

static bool refuseIfFault() {
    if (!faultLatched) return false;
    Serial.printf("[TU CHOI] He dang KHOA (FAULT): %s. Thao xoan bang nut JOG roi tha o ngan Thuy tinh.\n", faultWhy);
    return true;
}

// Đưa ống từ vị trí đã biết tới station t (một chặng), kể cả lần thử lại bằng
// canh giờ khi vừa phát hiện IR hỏng. Vị trí phải đã biết (curIdx >= 0).
static bool moveTo(int t) {
    if (curIdx == t) {
        // Xác nhận lại bằng cảm biến nếu được — ống có thể đã bị đẩy khỏi chỗ đậu.
        if (!curEstimated && !isDead(t) && !(irMask() & (1u << t))) {
            Serial.printf("[CANH BAO] So sach ghi %s nhung IR khong con bi che — xac dinh lai.\n", stName(t));
            curIdx = IDX_NONE;
            if (!locate(true)) return false;
        }
        if (curIdx == t) return true;
    }
    MoveResult r = runMove(curIdx, t);
    if (r == MV_RETRY && !estop && !faultLatched && curIdx >= 0) {
        Serial.println("[ROTATE] Thu lai bang CANH GIO cho cam bien vua hong...");
        r = runMove(curIdx, t);
    }
    return r == MV_OK && curIdx == t;
}

// Mô hình vận hành: MỌI chu kỳ xuất phát từ HOME (quay tới ngăn → xả → về
// HOME). Ống đứng ở ngăn khác HOME lúc nhận lệnh chỉ có thể là vì chu kỳ trước
// bị ngắt giữa chừng (mất điện, dừng khẩn, lỗi) — khi đó về HOME TRƯỚC rồi mới
// quay tới ngăn đích, không bao giờ đi tắt ngăn→ngăn.
bool motionRotateTo(int target) {
    Op op;
    if (refuseIfFault()) return false;
    const int t = stationIdx(target);
    if (t < 0) { Serial.println("[ERROR] target khong hop le (1-4)"); return false; }

    if (curIdx == IDX_NONE) {
        Serial.println("[AUTO-SEEK] Chua biet vi tri — xac dinh truoc khi quay...");
        if (!locate(true)) return false;
    }

    if (curIdx != STATION_HOME_IDX && t != STATION_HOME_IDX) {
        Serial.printf("[ROTATE] Ong dang o %s, KHONG phai HOME — chu ky truoc bi ngat. Ve HOME truoc...\n",
                      stName(curIdx));
        if (!moveTo(STATION_HOME_IDX)) { printState(); return false; }
    }

    const bool ok = moveTo(t);
    if (ok) {
        noteSuccess();
        Serial.printf("[ROTATE_DONE] Da den %s%s.\n", stName(t), curEstimated ? " (uoc luong bang canh gio)" : "");
    }
    printState();
    return ok;
}

bool motionGoHome() {
    Op op;
    if (refuseIfFault()) return false;
    Serial.println("[HOME] Ve HOME (Thuy tinh)...");
    return motionRotateTo(HOME_POS);
}

bool motionHomeOnBoot() {
    Op op;
    printHint();
    if (nv.deadMask) {
        Serial.print("[NVS] Cam bien dang danh dau CHET:");
        for (int i = 0; i < STATION_COUNT; i++) if (isDead(i)) Serial.printf(" %s", stName(i));
        Serial.println(" — chay che do suy giam.");
    }
    Serial.printf("[BOOT] Tu ve HOME sau %dms — dung khan / rut nguon NGAY neu chua san sang...\n",
                  BOOT_HOME_GRACE_MS);
    if (waitMs(BOOT_HOME_GRACE_MS)) {
        Serial.println("[BOOT] Da HUY tu ve HOME theo lenh dung khan.");
        return false;
    }
    if (faultLatched) {
        // Chốt từ lần chạy trước. Chỉ gỡ khi ống ĐANG ĐỨNG trên Thủy tinh (người
        // vận hành đã quay tay về đó, dây thẳng) — Thủy tinh là station duy nhất
        // không mơ hồ về độ xoắn. IR Thủy tinh đã chết thì không tin được → giữ khóa.
        Serial.printf("[BOOT] Lan truoc da KHOA (FAULT): %s\n", faultWhy);
        if (irMask() != (1u << STATION_HOME_IDX)) {
            printIrDump();
            Serial.println("[BOOT] Ong KHONG dung tren Thuy tinh — giu KHOA, motor khong chay.");
            Serial.println("       Quay tay ong ve Thuy tinh (day thang) roi reset, hoac JOG ve Thuy tinh.");
            return false;
        }
        Serial.println("[BOOT] Ong dang o Thuy tinh — coi nhu da thao xoan, MO KHOA.");
        faultLatched = false;
        faultWhy     = NULL;
        consecFail   = 0;
        if (nvOk) prefs.remove("fault");
    }
    if (!locate(true)) {
        Serial.println("[BOOT] KHONG xac dinh duoc vi tri.");
        return false;
    }
    if (curIdx != STATION_HOME_IDX)
        Serial.printf("[BOOT] Dang o %s, khong phai HOME — chu ky truoc bi ngat giua chung.\n", stName(curIdx));
    bool ok = motionGoHome();
    if (!ok) Serial.println("[BOOT] KHONG ve duoc HOME. Kiem tra co cau/nguon TRUOC khi nhan vat that.");
    return ok;
}

// Mở khóa CHỈ KHI ống đứng đúng trên Thủy tinh (người đã jog / quay tay về HOME,
// dây thẳng) — cùng tiêu chí với boot. Bỏ gợi ý vị trí cũ trong NVS rồi dò lại.
// Không quay motor khi IR Thủy tinh còn che. Không FAULT → true.
static bool unlockAtHome();

bool motionUnlockIfAtHome() {
    if (!faultLatched) return true;
    if (irMask() != (1u << STATION_HOME_IDX)) return false;
    return unlockAtHome();
}

// Lệnh UNLOCK từ Pi: người vận hành đã xác nhận dây thẳng + ống ở Thủy tinh. Khác
// bản trên ở chỗ chấp nhận cả IR Thủy tinh từng bị đánh dấu chết, miễn là nó đang
// thấy ống — khi đó gỡ luôn dấu chết (kẹt mức thấp thật thì lần quay sau tự đánh lại).
bool motionOperatorUnlock() {
    const uint8_t home = 1u << STATION_HOME_IDX;
    const uint8_t raw  = irMask(true);
    if (!(raw & home) || (raw & ~home & ~nv.deadMask)) {
        printIrDump();
        Serial.println("[UNLOCK] TU CHOI — can IR Thuy tinh thay ong va khong IR song nao khac bao.");
        return false;
    }
    nv.deadMask &= ~home;
    return unlockAtHome();
}

const char* motionLastFaultReason() { return lastFaultWhy; }

int motionIrStatus() {
    const uint8_t raw = irMask(true);
    int s = faultLatched ? 1 : 0;
    for (int i = 0; i < STATION_COUNT; i++) {
        if (raw & (1u << i)) s |= 1 << STATION[i].pos;
        if (isDead(i))       s |= 1 << (STATION[i].pos + 8);
    }
    return s;
}

static bool unlockAtHome() {
    Op op;
    Serial.println("[FAULT] Mo khoa — bo goi y vi tri cu trong NVS, xac dinh lai tu dau...");
    faultLatched = false;
    faultWhy     = NULL;
    consecFail   = 0;
    if (nvOk) prefs.remove("fault");
    curIdx       = IDX_NONE;
    nv.moving    = 0;
    nv.lastIdx   = nv.fromIdx = nv.toIdx = IDX_NONE;
    nvCommit();

    if (!locate(false)) {
        Serial.println("[FAULT] Van khong xac dinh duoc vi tri.");
        if (!estop) latchFault("khong xac dinh duoc vi tri sau khi mo khoa");
        return false;
    }
    Serial.println("[FAULT] Da mo khoa.");
    return true;
}
// ------------------------------------------------------------ Jog

void motionJogStart(int dir) {
    waitDeadtime();
    curIdx = IDX_NONE;
    curEstimated = false;
    nv.moving = 0;
    nv.lastIdx = nv.fromIdx = nv.toIdx = IDX_NONE;   // quay tay: mọi gợi ý cũ vô nghĩa
    nvCommit();                                      // ghi TRƯỚC khi motor chạy
    motorGo(dir);
}

void motionJogStop() { motorBrake(); }

// ------------------------------------------------------------ In trạng thái

static void printState() {
    Serial.printf("[STATE] vi tri=%s%s | xoan=", stName(curIdx), (curIdx >= 0 && curEstimated) ? " (uoc luong)" : "");
    if (curIdx < 0) Serial.print("?");
    else            Serial.printf("%+d do", STATION[curIdx].twistDeg);
    Serial.printf(" | CW tFirst/tMid=%u/%ums  CCW=%u/%ums\n",
                  nv.tFirst[0], nv.tMid[0], nv.tFirst[1], nv.tMid[1]);
    if (nv.deadMask) {
        Serial.print("        IR CHET:");
        for (int i = 0; i < STATION_COUNT; i++) if (isDead(i)) Serial.printf(" %s", stName(i));
        Serial.println(" — che do suy giam");
    }
    if (faultLatched)
        Serial.printf("        !! DANG KHOA (FAULT): %s — JOG ve Thuy tinh de mo khoa.\n", faultWhy);
    else if (consecFail)
        Serial.printf("        canh bao: %d/%d lan loi lien tiep.\n", consecFail, MOTION_MAX_CONSEC_FAIL);
}

// ------------------------------------------------------------ Khởi tạo

void motionBegin() {
    // Không pinMode cho chân motor: LEDC chiếm quyền qua GPIO matrix.
    ledcSetup(MOTOR_LEDC_CH_IN1, MOTOR_LEDC_FREQ, MOTOR_LEDC_BITS);
    ledcSetup(MOTOR_LEDC_CH_IN2, MOTOR_LEDC_FREQ, MOTOR_LEDC_BITS);
    ledcAttachPin(PIN_MOTOR_IN1, MOTOR_LEDC_CH_IN1);
    ledcAttachPin(PIN_MOTOR_IN2, MOTOR_LEDC_CH_IN2);
    motorCoast();

    // GPIO 34/35 input-only, không có trở kéo nội. DO của LM393 là open-collector,
    // mức HIGH nhờ trở kéo trên module (xem CLAUDE.md về chia áp 10k+20k).
    for (int i = 0; i < STATION_COUNT; i++) {
        pinMode(STATION[i].pin, INPUT);
        attachInterruptArg(digitalPinToInterrupt(STATION[i].pin), irIsr,
                           (void*)(intptr_t)i, IR_ACTIVE_LOW ? FALLING : RISING);
    }

    nvDefaults(nv);
    nvOk = prefs.begin("motion", false);
    if (!nvOk) {
        Serial.println("[NVS] KHONG mo duoc NVS — chay khong co goi y vi tri.");
    } else if (prefs.getBytesLength("st") == sizeof(NvState)) {
        NvState s;
        prefs.getBytes("st", &s, sizeof s);
        if (s.ver == NV_VER) nv = s;
    }
    nvSaved = nv;

    faultLatched = false;
    faultWhy     = NULL;
    consecFail   = 0;
    if (nvOk && prefs.isKey("fault")) {
        prefs.getString("fault", faultBuf, sizeof faultBuf);
        faultLatched = true;
        faultWhy     = faultBuf[0] ? faultBuf : "(khong ro ly do)";
        lastFaultWhy = faultWhy;
        Serial.printf("[NVS] Chot FAULT tu lan chay truoc: %s\n", faultWhy);
    }
    curIdx       = IDX_NONE;
    curEstimated = false;
}
