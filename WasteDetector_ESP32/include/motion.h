#pragma once

// ============================================================
// motion — engine quay ống: motor DRV8871 + 4x TCRT5000, HOME = cảm biến Thủy tinh
// ============================================================
// Dùng bởi task_realtime.cpp.
// Mô hình cung + hằng số: config.h. Cơ chế chi tiết: đầu motion.cpp.

#include "config.h"

// Khởi tạo LEDC motor, ISR 4 chân IR, mở NVS và nạp trạng thái lần chạy trước.
// Gọi MỘT lần, trong task sẽ điều khiển motor (Core 1).
void motionBegin();

// Bắt buộc về HOME khi khởi động. Gọi MỘT lần ngay sau motionBegin(), TRƯỚC
// khi nhận lệnh. Chờ BOOT_HOME_GRACE_MS (có thể dừng khẩn trong lúc chờ), đọc
// IR xác định vị trí — đứng lưng chừng thì dò — rồi quay về Thủy tinh.
// FAULT được lưu NVS: còn chốt từ lần trước thì chỉ tự gỡ khi ống đang đứng
// trên Thủy tinh, ngược lại trả về false và motor không chạy.
bool motionHomeOnBoot();

// Vị trí hiện tại: WASTE_PLASTIC..WASTE_METAL, hoặc WASTE_NONE (chưa biết).
int  motionPosition();

// Quay tới một ngăn (WASTE_PLASTIC..WASTE_METAL). Chưa biết vị trí thì tự dò trước.
bool motionRotateTo(int target);

// Về HOME = motionRotateTo(HOME_POS).
bool motionGoHome();

// ------------------------------------------------------------ Bảo vệ
bool        motionFaulted();
// Mở khóa CHỈ KHI ống đang đứng trên Thủy tinh (IR Thủy tinh sống và là cái duy
// nhất bị che) — tiêu chí giống lúc boot. Bỏ gợi ý vị trí cũ trong NVS rồi dò lại.
// Không quay motor. Không FAULT → true; không mở được → false.
bool        motionUnlockIfAtHome();
// Như trên nhưng cho lệnh UNLOCK của Pi: nhận cả IR Thủy tinh đã bị đánh dấu chết
// (gỡ dấu) nếu nó đang thấy ống. Thành công → vị trí = HOME. Không quay motor.
bool        motionOperatorUnlock();
// Trạng thái đóng gói để báo Pi: bit 0 = đang FAULT, bit <mã rác 1-4> = IR ngăn đó
// đang báo có vật, bit <mã rác + 8> = IR ngăn đó bị đánh dấu chết.
int         motionIrStatus();
// Lý do FAULT gần nhất (còn giữ sau khi mở khóa), NULL nếu chưa từng. Core 0 đọc được.
const char* motionLastFaultReason();

// Dừng khẩn: hàm được gọi mỗi ~2ms trong MỌI lúc motor chạy (quay, dò, chờ
// boot). Trả về true → phanh ngay, hủy cả chuỗi thao tác đang chạy.
void motionSetAbortPoll(bool (*fn)());

// ------------------------------------------------------------ Jog tháo xoắn
// Quay TỰ DO, không IR, không trần xoắn, không bị FAULT chặn — lối thoát khi
// dây đã cuốn. Caller tự gọi motionJogStop(). Sau jog vị trí = CHƯA BIẾT.
void motionJogStart(int dir);
void motionJogStop();
