# SmartPhoneMini (Gemini Live Edition — ES3C28P)

Bản tùy biến từ **SmartPhoneMini_Public** (GPL-3.0, © Xuan.NHT), giữ nguyên toàn bộ hệ điều hành và ứng dụng gốc (Đồng hồ, Lịch, Ghi chú, Vẽ, Máy tính, Thời tiết, Tệp, Dọn dẹp, Nhạc, Game, J2ME, YouTube...), **chỉ thay thế phần Trợ lý AI** sang kết nối trực tiếp **Google Gemini Live API** (WebSocket 2 chiều, âm thanh gốc 24kHz -> 16kHz).

## Tính năng Trợ lý Gemini Live mới
1. **Đổi nhanh giữa Live 1 và Live 4 (1 chạm ngay đầu app Trợ lý, tự lưu NVS):**
   - **Live 1:** `models/gemini-3.1-flash-live-preview` (phản hồi nhanh, gọi tool mượt)
   - **Live 4:** `models/gemini-4-live`
   - Chạm nút `Live 1` / `Live 4` -> lập tức chuyển model và kết nối lại.
2. **2 chế độ vận hành (1 chạm đổi ngay bằng nút `Ngầm: Bật / Tắt`, tự lưu NVS):**
   - **Vào app tự kết nối:** Mở app *Trợ lý* là tự động kết nối WebSocket Gemini Live và sẵn sàng đàm thoại luôn.
   - **Mic luôn mở ngầm (`Ngầm: Bật`):** Khi đóng app (ở màn chính, app khác hoặc màn hình khóa/tắt đèn nền), máy chạy ngầm ESP-SR WakeNet9 offline (`"Jarvis"`, `"Alexa"`, `"Hi ESP"`) không tốn API, tự tắt ampli loa để im lặng và tự nhường loa cho Nhạc/YouTube/Báo thức. Khi gọi từ đánh thức -> tự đánh thức màn hình, mở khóa, mở app *Trợ lý* và kết nối Live ngay!
3. **Bảo tắt là tự thoát & ngắt kết nối:**
   - Nói *"tắt đi"*, *"thoát đi"*, *"ngắt kết nối"*, *"tạm biệt"* -> Gemini chào ngắn rồi gọi tool `end_conversation` (có kèm bộ lọc từ khóa dự phòng) -> tự động đóng app *Trợ lý*, ngắt WebSocket (0 tốn API) và quay về chế độ nghe ngầm (nếu đang bật).
4. **Ngắt lời (Barge-in) & Công cụ điện thoại:**
   - Chạm quả cầu khi AI đang nói để ngắt lời ngay.
   - Hỗ trợ giọng nói chỉnh âm lượng (`set_volume`), đặt báo thức (`alarm_add`), đặt hẹn giờ (`timer_start`).

## Các file đã sửa / thêm
- **Thêm mới:** `main/sys/gemini_live.h`, `main/sys/gemini_live.c`
- **Cập nhật (chỉ phục vụ Trợ lý):**
  - `main/apps/app_assistant.c`, `main/apps/assistant_ui.h`, `main/apps/assistant_ui.c`
  - `main/sys/audio.h`, `main/sys/audio.c` (thêm `audio_try_acquire` và `audio_set_amp` cho mic ngầm)
  - `main/sys/settings.h`, `main/sys/settings.c` (lưu lựa chọn Live 1/4 và Ngầm Bật/Tắt vào NVS)
  - `main/main.c` (khởi chạy dịch vụ mic ngầm `glive_bg_init()`)
  - `main/CMakeLists.txt`, `sdkconfig.defaults` (bundle chứng chỉ gốc TLS đầy đủ cho `generativelanguage.googleapis.com`)

## Build & Nạp trên PC (ESP-IDF 5.4.x)
```bash
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```
*(Đổi `COMx` thành cổng COM của mạch LCDWiki ES3C28P N16R8).*

> **Bản công khai (Public):** Đã xóa API key cá nhân. Để dùng Trợ lý Gemini Live (có **tự động xoay tua 2 khóa API × Live 1/4**: `API 1 Live 1 → API 1 Live 4 → API 2 Live 1 → API 2 Live 4 → quay lại API 1`), hãy lấy khóa API miễn phí tại https://aistudio.google.com/apikey và điền vào `GLIVE_DEFAULT_API_KEY_1` / `GLIVE_DEFAULT_API_KEY_2` trong `main/sys/gemini_live.c` hoặc lưu NVS `glive/api_key` & `glive/api_key2`.
