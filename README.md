# ZeroRemote

Client RDP, VNC, SSH và SCP cho M5 CardputerZero: màn 320x170, ít RAM, chỉ có bàn phím.

- **RDP** (FreeRDP 3, có NLA): chọn khổ màn từ 640x340 đến 1600x850. Khoảng 50-55 MB RAM khi kết nối.
- **VNC** (libvncclient): khoảng 10 MB RAM với màn 1280x720.
- **Clipboard** dùng chung hai chiều cho RDP và VNC (chữ, tối đa 256 KB): copy bên này, Ctrl+V bên kia và ngược lại.
- **Copy/paste file**: Alt+C chọn file hoặc thư mục để gửi, Alt+G nhận thứ vừa copy bên kia về `~/Downloads` (không ghi đè, tên trùng thì thêm số).
  - RDP: file nằm trên clipboard, qua bên kia bấm Ctrl+V.
  - VNC: giao thức không có phần file nên app chép qua SSH tới cùng địa chỉ, gửi vào Downloads bên kia. Máy đó phải bật SSH.
  - Trong ZeroDesk (từ 0.4.0): file copy ở trình quản lý file dùng được luôn, file nhận về dán lại được.
- **Chia file qua RDP**: Windows thấy ổ `Zero`, chính là `~/Downloads` của máy này. Bật/tắt cho từng máy.
- **Âm thanh RDP**: nghe tiếng máy kia trên loa máy này. Từng máy chọn được: nghe ở đây, để máy kia kêu, hoặc tắt.
- **Micro**: RDP chọn "Nghe + micro máy này" ở mục Âm thanh (mặc định tắt; khi bật, app bên kia mở micro lúc nào cũng được).
  VNC không có tiếng lẫn micro, nên menu Fn+H, mục "Tiếng + micro" đưa cả hai qua SSH: máy kia phải là Linux có `pactl`, `parec`.
  Khi micro bật, app tự chạy khử vọng và lọc ồn của PipeWire (WebRTC) cho riêng phiên đó, khoảng 10% một nhân CPU.
- **Trong ZeroDesk** (từ 0.4.0): RDP và VNC mở ở cửa sổ riêng, đúng độ phân giải, dùng chuột thật, hiện hình con trỏ của máy kia.
  Đổi cỡ cửa sổ thì Windows đổi khổ màn theo (VNC thì phóng vừa cửa sổ). Alt+Enter toàn màn hình, Fn+H (bàn phím ngoài: Win+H) mở menu, Alt+Q ngắt.
- **SSH**: mở `ssh` trong ZeroTerm.
- **SCP**: hai khung, trái là máy này, phải là máy từ xa. Đi qua `ssh` nên dùng chung key và known_hosts.

## Phím

| Ở đâu | Phím | Việc |
|---|---|---|
| Danh sách | Enter / N / E / D | kết nối / thêm / sửa / xoá |
| | S | máy SSH: chép file |
| RDP, VNC | Fn+F Z X C | di con trỏ |
| | Fn+Enter | click, giữ lâu là chuột phải |
| | Fn+Space | cầm để kéo, bấm lại để thả |
| | Fn+L / Fn+M | cuộn |
| | Alt+1 / Alt+2 | thu nhỏ / phóng to |
| | Alt+M | đổi giữa chuột và phím mũi tên |
| | Alt+D / Alt+V / Alt+R | double click / gõ clipboard / tải lại hình |
| | Fn+H | menu: Win, Ctrl+Alt+Del, Alt+Tab... |
| | Alt+Q | ngắt kết nối |
| Chép file | Tab, Space, G | đổi khung, đánh dấu, chép |
| | N / R / D / H | tạo thư mục / đổi tên / xoá / file ẩn |

Bàn phím ngoài không có Fn: giữ phím Win thay Fn.

## Cần biết

- Mật khẩu đã lưu nằm dạng chữ thường trong `~/.config/zeroremote/hosts.conf` (quyền 0600). Để trống thì app hỏi mỗi lần.
- Lần đầu gặp một máy, khoá SSH hoặc chứng chỉ RDP được nhớ lại. Lần sau bị đổi thì app cảnh báo.
- VNC thường không mã hoá: chỉ nên dùng trong mạng nhà hoặc qua Tailscale.
- Chỉ bật bộ gõ tiếng Việt ở một bên. Unikey bên Windows đang bật thì "dir" sẽ thành "dỉ".
- Khi đang nối, máy từ xa đọc được clipboard, và đọc/ghi được `~/Downloads` nếu bật chia file. Máy lạ thì chọn "Chia file: Không".
- Nhận file qua VNC cần trình quản lý file bên kia để đường dẫn vào clipboard dạng chữ (nhiều app Linux có, Windows Explorer thì không). Server VNC đời cũ không nhận chữ có dấu qua clipboard, lúc đó dùng Alt+V.
- RDP không vào được máy bắt buộc kênh đồ hoạ RDPGFX (như GNOME Remote Desktop).

## Build

    sudo apt install freerdp3-dev libvncserver-dev
    make && make deb

Test ngoài màn hình thật: `tools/zr-test.py`.
