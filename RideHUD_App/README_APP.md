# App Điện Thoại Ride HUD (Bluetooth BLE GPS & Chỉ đường)

App điện thoại nhẹ dạng **Web Bluetooth PWA** (chạy trực tiếp trên **Google Chrome Android**, hoặc **Bluefy** trên iOS), gửi GPS thực tế, tốc độ `km/h`, hướng đi, tên đường và chỉ dẫn rẽ sang mạch **ESP32-S3 SmartPhoneMini** qua **Bluetooth Low Energy (BLE)**.

## Cách dùng nhanh trên điện thoại Android

> **Lưu ý của Chrome:** Web Bluetooth + GPS yêu cầu mở qua **HTTPS** (hoặc `localhost`).

### Cách 1 (Khuyên dùng — dùng mọi lúc ngoài đường không cần PC)
1. Tải thư mục `RideHUD_App/` lên **GitHub Pages** (hoặc Netlify Drop / Vercel miễn phí) để có link `https://...`.
2. Mở link đó bằng **Chrome** trên điện thoại Android -> bấm menu `⋮` -> **Cài đặt ứng dụng / Thêm vào màn hình chính**.
3. Trên ESP32-S3: mở app **Bản đồ** (máy tự xoay ngang `320×240` và phát Bluetooth tên `SmartPhoneMini-HUD`).
4. Trên điện thoại: mở app **Ride HUD** -> bấm **Kết nối Bluetooth ESP32** -> chọn **`SmartPhoneMini-HUD`** -> bấm **Bật GPS thực tế** (hoặc **Chạy thử mô phỏng** để test trong nhà!).

### Cách 2 (Test nhanh trên cùng mạng Wi-Fi / PC)
Chạy một HTTPS server nhỏ hoặc mở trên PC/Android qua Chrome (`chrome://flags` nếu test local HTTP).

---

## Thông số Giao thức BLE (cho bác nào muốn tự viết thêm app Android APK)
- **Tên thiết bị BLE:** `SmartPhoneMini-HUD`
- **Service UUID (NUS):** `6e400001-b5a3-f393-e0a9-e50e24dcca9e`
- **RX Characteristic (Phone -> ESP32, Write / Write Without Response):** `6e400002-b5a3-f393-e0a9-e50e24dcca9e`
- **TX Characteristic (ESP32 -> Phone, Read / Notify):** `6e400003-b5a3-f393-e0a9-e50e24dcca9e`
- **Định dạng dữ liệu JSON (kết thúc bằng `\n`):**
  ```json
  {"lat":21.02851,"lon":105.85420,"spd":48,"hdg":90,"lim":60,"rd":"QL1A","nav":"Rẽ phải Nguyễn Trãi","dist":"250m","t":2,"bat":85}
  ```
  - `t`: `0`=không, `1`=đi thẳng, `2`=rẽ phải, `3`=rẽ trái, `4`=quay đầu, `5`=đến nơi.
