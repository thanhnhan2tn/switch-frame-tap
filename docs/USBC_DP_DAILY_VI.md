# Dùng Switch OLED với Dell U2723QE qua một cáp USB-C

**Trạng thái hiện tại — thử nghiệm.** Mốc trước khi thêm giám sát là commit `4a48b8d` (Daily RC1) trên HOS 22.0.0. Chưa có log phần cứng sau bản khôi phục sink và chưa xác nhận đủ điều kiện thay dock chính. Mục tiêu trước mắt là hình ổn định ở 1080p60, sạc trong lúc chơi, âm thanh qua đường xuất hình khi có thiết bị phát, tự trở lại handheld sau khi rút. USB hub, Ethernet và các chức năng riêng của dock cần đánh giá riêng.

## Dùng hằng ngày sau khi đạt điều kiện phát hành

- Trong Manager chọn **USB-C Monitor (Direct DP)** một lần, lưu và khởi động lại. Giữ cấu hình hiện có của U2723QE với Pin C, ưu tiên High Resolution. Tắt dump sau khi lấy đủ dữ liệu. Không cần ứng dụng viewer hay bật streaming. Các tùy chọn stream vẫn nằm trong INI để dùng khi chọn lại USB hoặc mạng.
- Bản tối ưu chỉ dành cho cài đặt release qua INI. Tệp thử nghiệm `applet-mitm.armed` có thể thay thế cấu hình. Không chỉnh điện áp, dòng, bảo vệ nguồn hay trạng thái HPD để giả lập thành công.
- Muốn cập nhật gói thì tắt máy và dùng thiết bị đọc SD hoặc Hekate UMS. Sao lưu tệp đang chạy ra máy tính, chép NSP thành `atmosphere/contents/0100000000000C20/exefs.nsp`, so sánh SHA-256, tháo ổ an toàn rồi khởi động lại. Giữ nguyên thư mục cấu hình. Nếu có lỗi boot hoặc hồi quy, phục hồi tệp đã lưu bằng UMS. Bản 87878d8 là mốc so sánh, vẫn còn lỗi chưa xác minh.
- Sau cập nhật HOS cao hơn 22.0.0, bản tối ưu tạm ngừng cả hai nhóm patch. Không bật lại trước khi đối chiếu dump, kiểm tra các nhánh và thử trên máy thật. Quy tắc cũ cho HOS trước 22.0.0 vẫn giữ nguyên.

## Bằng chứng và cách đọc kết quả

Hai log trước bản 87878d8 có năm đợt kết nối. Bốn đợt ghi nhận Switch là nguồn. Một đợt ghi nhận DP và PDO 15 V/3 A, nhưng dùng bit sẵn sàng tổng hợp và thiếu OMM. Không xác định được tỷ lệ hiển thị thành công từ các mẫu này. Bản 87878d8 chỉ nối lại luồng gốc nếu chip đã chuyển sang nhận điện khi HOS đang xử lý nhánh cấp điện. Thiết bị giữ nguyên vai trò nguồn vẫn là trở ngại chính.

Chạy `python3 tools/usbdp_report.py` trên Mac khi ổ SWITCH SD đã gắn, hoặc truyền đường dẫn tới một tệp `usbdp-diag.log`. Chương trình chỉ đọc. Bản Monitor Preview theo dõi trong suốt thời gian sysmodule chạy. Sau một thay đổi, khoảng cách giữa hai lần đọc là 1 giây, tăng lên 2 rồi 5 giây khi ổn định. Thay đổi ngắn giữa hai lần đọc có thể bị bỏ sót. Ghi log khi trạng thái đổi và sau 15 phút không đổi. Thời gian tính từ khi luồng giám sát bắt đầu bằng bộ đếm hệ thống.

Giữ tối đa hai tệp, mỗi tệp 256 KiB. Khi boot hoặc đầy tệp hiện tại, chuyển log sang `usbdp-diag.prev.log`. Có thể đọc riêng tệp trước bằng cách truyền đường dẫn cho công cụ. Khi xoay do đầy, phiên kết nối có thể nằm trên hai tệp.

## Gói Monitor Preview cho máy đã cài Daily

1. Sao lưu cả sysmodule và Manager đang dùng. Giải nén gói cập nhật vào gốc thẻ SD. Gói chỉ thay đổi hai tệp `atmosphere/contents/0100000000000C20/exefs.nsp` và `switch/switch-frame-tap/switch-frame-tap.nro`. Giữ nguyên launcher, cấu hình và cờ boot. Không dùng gói này cho máy chưa cài Switch Frame Tap.
2. Khởi động lại một lần. Nếu đã chọn DP, vào Home của Switch Frame Tap để xem kết nối. Khi máy vẫn đang cấp điện, thẻ trạng thái sẽ hiện **Switch supplying power**. Nếu hiển thị **TV mode active**, hệ điều hành đã báo chế độ TV. Vẫn cần tín hiệu thực để xác nhận Dell có hình.
3. Nếu Manager hiện **Display patches incomplete**, xem các dòng lỗi trong log. **Unsupported firmware** nghĩa là bản này không áp dụng patch trên phiên bản đó. Khi dùng Manager cũ sẽ không có thông tin mới. Nếu cần quay lại, khôi phục cả hai tệp đã sao lưu rồi boot lại.
4. Bộ theo dõi chỉ đọc trạng thái. Mất dịch vụ thì thử đọc lại ở chu kỳ kế tiếp. Không phát lệnh PR_SWAP, reset cổng hoặc ép TV Mode. Không dùng chức năng cập nhật upstream để cập nhật bản tùy chỉnh này.

| Trạng thái | Hướng kiểm tra |
|---|---|
| pd_unavailable | Kiểm tra mã lỗi dịch vụ. Không tính là tháo cáp. |
| source | Switch cấp điện. Xác minh trình tự USB PD trước khi điều tra HPD. |
| sink_wait_dfp | Đã ở vai trò nhận điện, kiểm tra vai trò dữ liệu. |
| sink_wait_dp | Đối chiếu hợp đồng nguồn và kết quả Enter Mode, cấu hình chân. |
| dp_wait_ready | Kiểm tra HPD thật và thông báo thay đổi. |
| ready_wait_tv | Đối chiếu sự kiện cradle và OMM. |
| mode_unknown | Thiếu dữ liệu OMM đáng tin cậy. |
| tv_mode | HOS báo TV Mode. Xác minh tín hiệu thực trên Dell, EDID, âm thanh. |

## Thứ tự triển khai

1. **Giảm tải nền — đã thực hiện trong bản tối ưu.** Loại cờ khởi chạy VIC, debug capture, stream HOME và mã hóa cho DP. Bỏ lượt quét tính dung lượng nếu không dump. Ghi nhãn trạng thái và chặn patch trên firmware mới hơn. Chưa đo tải CPU, pin và độ trễ trên Switch.
2. **Ưu tiên cao nhất — tìm nguyên nhân giữ vai trò nguồn.** Dùng bộ phân tích PD xuyên tuyến hỗ trợ DP Alt Mode và đo VBUS đồng bộ trên bàn thử. Đối chiếu CC, Source Capabilities, Request, Accept, PS_RDY, trạng thái nguồn OTG, sự kiện PTM và vai trò dữ liệu. Xác định Dell có gửi hoặc nhận yêu cầu đổi vai trò hay không. Nếu tìm thấy đường điều phối chuẩn được xác thực trên OLED, thử một yêu cầu có giới hạn mỗi phiên, dừng khi bị từ chối, lỗi, hết thời gian hoặc tháo cáp. Khi chưa xác minh, giữ nguyên điều khiển nguồn HOS. Không gọi lệnh chip trực tiếp hay lặp reset.
3. **Theo dõi lâu dài — đã thêm lấy mẫu thích ứng, hai tệp log và trạng thái Manager.** Tiếp theo cần xác minh API sự kiện gắn/tháo và sleep/wake, đo điện năng thực, thêm bộ đếm khôi phục khi có đường xử lý phần cứng đã kiểm chứng.
4. **Ổn định hiển thị.** Chỉ khi nhận nguồn ổn định mới kiểm tra VDO thực và cấu hình chân được màn hỗ trợ. Kiểm tra HPD muộn, mất HPD, sleep/wake và chuyển input. Dừng mọi khôi phục khi tháo cáp. Nếu OMM đã chuyển mà Dell đen, kiểm tra liên kết DP và EDID trên bàn thử. Không suy ra có hình từ một cờ phần mềm.
5. **Phát hành.** Dùng bộ gá tự động hoặc thu thập qua sử dụng tự nhiên. Không yêu cầu người dùng lặp lại từng lần cắm. Giữ một bản ổn định và một bản thử nghiệm riêng, chỉ thay bản ổn định khi vượt qua các tiêu chí bên dưới.

## Tiêu chí đề xuất trước khi thay dock chính

- 20 lần boot có cáp, 30 lần kết nối lại, 30 lần sleep/wake, 10 lần đổi input hoặc đánh thức màn. Chia đều hai chiều cáp. Mỗi lần phải có hình trong 10 giây từ khi cả hai đầu sẵn sàng, không cần thao tác phục hồi. Khi rút phải về handheld trong 5 giây.
- Chạy game 4 giờ ở 1080p60, kiểm tra hình, tiếng qua thiết bị âm thanh phù hợp, tay cầm, trạng thái sạc và nhiệt. Không mất tín hiệu, treo, tụt pin liên tục hoặc có cảnh báo nguồn. Kiểm tra riêng sạc thường, dock gốc và khả năng quay lại các chế độ stream.
- Lưu kết quả theo từng phiên và firmware. Bất kỳ lỗi nguồn hoặc crash nào cũng dừng phát hành. Nếu không xác thực được đổi vai trò an toàn, duy trì dock hiện có cho nhu cầu ổn định.

## Kiểm thử cục bộ

Chạy từ thư mục gốc của dự án. Bộ ARM64 cần Apple Silicon và bản dump USB gốc của HOS 22.0.0 do chủ máy cung cấp.

```sh
clang++ -std=c++20 -Itier4/applet-mitm/source tier4/applet-mitm/test/usbdp_test.cpp -o /tmp/usbdp_test && /tmp/usbdp_test
python3 tools/usbdp_report.py --selftest
python3 tier4/applet-mitm/test/usbdp_resume_test.py ../usb-code-fw22.bin
```

Các test này kiểm tra phần mềm. Việc tái hiện nhánh CPU với PTM và I²C giả lập không đo được điện áp hay tín hiệu hình ảnh.
