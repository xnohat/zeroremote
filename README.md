# ZeroRemote

Client RDP, VNC, SSH và SCP cho M5 CardputerZero: màn 320x170, ít RAM, chỉ có bàn phím.

- **RDP** (FreeRDP 3, có NLA): chọn khổ màn từ 640x340 đến 1600x850. Khoảng 50-55 MB RAM khi kết nối.
- **VNC** (libvncclient): khoảng 10 MB RAM với màn 1280x720.
- **Clipboard** dùng chung hai chiều cho RDP và VNC (chữ, tối đa 256 KB): copy bên này, Ctrl+V bên kia và ngược lại.
- **Chia file qua RDP**: Windows thấy ổ `Zero`, chính là `~/Downloads` của máy này. Bật/tắt cho từng máy.
- **Âm thanh RDP**: nghe tiếng máy kia trên loa máy này. Từng máy chọn được: nghe ở đây, để máy kia kêu, hoặc tắt.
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
- VNC không có chuẩn chia file: dùng SCP. Server VNC đời cũ không nhận chữ có dấu qua clipboard, lúc đó dùng Alt+V.
- RDP chưa có micro, chưa copy/paste được file (chỉ chữ), và không vào được máy bắt buộc kênh đồ hoạ RDPGFX (như GNOME Remote Desktop).

## Build

    sudo apt install freerdp3-dev libvncserver-dev
    make && make deb

Test ngoài màn hình thật: `tools/zr-test.py`.
