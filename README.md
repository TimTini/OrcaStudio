# OrcaStudio p6 · LAN

Bản Windows x64 cộng đồng dựa trên [OrcaStudio v02.08.01.55-p6](https://github.com/jarczakpawel/OrcaStudio/tree/bef044f40bb957bd0967378705fc24ae20655c45). Mục tiêu là giữ trải nghiệm quản lý máy in, gửi in, xem camera và hỗ trợ BMCU của p6, đồng thời đưa các sửa lỗi tương thích từ [Bambu Studio 02.09.02.65](https://github.com/bambulab/BambuStudio/tree/v02.09.02.65) vào.

**[Tải bản Windows x64 · LAN 3](https://github.com/TimTini/OrcaStudio/releases/tag/v02.08.01.55-p6-lan.3)** · [Giấy phép AGPL-3.0](LICENSE.txt) · [Thay đổi theo file](CHANGES-p6.txt)

### Sử dụng

Bật WSL 2 và ảo hóa, giải nén toàn bộ ZIP vào thư mục có quyền ghi, rồi chạy OrcaStudio.exe. Cửa sổ có thể hiện tên OrcaSlicer. Lần đầu ứng dụng có thể cần thời gian để thiết lập môi trường Linux. Bản này chưa ký số. Không kèm tài khoản, thông tin máy in hay plugin mạng độc quyền. Tự thiết lập máy in và thành phần mạng theo hướng dẫn của p6. Sao lưu cấu hình trước khi nâng cấp.

Đã kiểm tra thực tế gửi in qua LAN và xem camera tại nhà trên bản thử. Khi ở ngoài mạng nhà có thể dùng Bambu Handy để gửi qua Cloud. Mã Cloud và BMCU của p6 được giữ lại. Chưa xác minh gửi Cloud từ desktop hay hoạt động BMCU trên từng firmware. Đây là bản cập nhật chọn lọc, vẫn mang số phiên bản p6 trong ứng dụng.

### LAN 3 · Tương thích preset và gửi lại

- Thêm Scarf Seam theo filament và cho phép Process ghi đè. Preset Orca cũ đã bật Scarf tiếp tục dùng thiết lập của Process.
- Thêm giới hạn tốc độ và gia tốc theo chiều cao, cùng tùy chọn thử nghiệm tránh đặt seam gần vùng nhô ra.
- Bổ sung PETG Matte và đưa PLA Pure vào danh mục cho A1 và A1 mini với đầu phun 0,2 / 0,4 / 0,6 / 0,8 mm.
- Giới hạn chung 10 lần gửi lại cho mỗi yêu cầu LAN, trong đó nhánh BMCU tối đa 3 lần. Khi chuyển từ LAN sang BMCU, kiểm tra máy, tệp và phản hồi mới. Không tiếp tục vòng LAN sau khi chuyển sang BMCU.
- Đã thử cắt lớp ngoại tuyến và mô phỏng gửi lại. Chưa xác nhận BMCU trên máy thật. Tránh gửi cùng tác vụ từ nhiều ứng dụng vì vẫn có nguy cơ in trùng.

### Mã nguồn ngày 13 tháng 12 năm 2026

Các thay đổi dưới đây đã có trong gói LAN 3.

- Giảm thao tác lặp khi khởi động và kiểm tra môi trường WSL. Giữ kết nối LAN đang hoạt động sau khi gửi file.
- Nếu tiến trình mạng WSL dừng bất ngờ, ứng dụng thử khôi phục tối đa hai lần, chờ lần lượt 5 và 30 giây. Khi khôi phục, ứng dụng không phát lại lệnh in của phiên cũ.
- Với lệnh in thông thường qua LAN có dùng AMS, nếu máy đã nhận file rồi trở về trạng thái rảnh, ứng dụng có thể tự gửi lại **tối đa hai lần**. Mỗi vòng hỏi trạng thái tối đa ba lần và cần hai phản hồi đầy đủ xác nhận đúng tác vụ, hàng đợi trống và máy chưa chạy. Cơ chế xử lý mã lỗi BMCU riêng vẫn được giữ.
- Hộp thoại gửi in hiển thị tiến trình thay cho đếm ngược. Ứng dụng chỉ tự chuyển sang Device khi máy báo RUNNING cho tác vụ khớp. Nếu chưa xác nhận được, hộp thoại vẫn mở. Khi hủy, ứng dụng chờ tác vụ gửi dừng trước khi đặt lại giao diện.

**Lưu ý khi thử bản mới** — Đợi kết quả và kiểm tra máy trước khi gửi thủ công lần nữa. Phản hồi có thể đến chậm nên vẫn có nguy cơ in trùng. Đã build Windows x64, thử cắt lớp và kiểm tra logic bằng dữ liệu mô phỏng. Cần kiểm chứng thêm trên máy thật, nhất là khi hủy gửi hoặc mất kết nối.

### Thay đổi ngày 12 tháng 12 năm 2026

- Sửa treo khi mở camera LAN. Khi đang tải video cục bộ, ứng dụng từng yêu cầu địa chỉ camera Cloud đồng bộ và có thể chờ tới 120 giây. Giới hạn yêu cầu thử lại TUTK cho kết nối từ xa có hỗ trợ. Giữ đường phát Cloud hiện có.
- Sửa lỗi xuất 3MF từ dòng lệnh khi dựng ảnh xem trước mà chưa có đối tượng ứng dụng wxWidgets.
- Chuyển 19 thay đổi theo file từ Bambu Studio, gồm ngưỡng đầu phun cho infill đồng tâm, tránh chia cho 0 ở Lightning, xử lý hình học AABB và Arachne, chỉ mục UV âm khi đọc OBJ, kiểm tra dữ liệu 3MF, pháp tuyến khi đo, ID đối tượng và các kiểm tra biên trên giao diện.
- Cập nhật có chọn lọc 216 preset BBL, thêm 11 preset PLA Palette gồm cấu hình cơ sở và các biến thể A1, A1 mini, A2L. Cập nhật danh mục BBL. Giữ các tùy chỉnh riêng của p6.
- Kiểm tra ngoại tuyến 64 tổ hợp thử lại camera. Cắt khối 20 mm và kiểm tra G-code trong 3MF với A1 PLA Basic, A1 PLA Palette và A1 mini PLA Palette.

### Nguồn và đóng gói

Bản chụp mã nguồn độc lập giữ giấy phép, tác giả và tài liệu gốc. Xem [hướng dẫn gốc](README-upstream.md) để biết thêm về p6. Các nhận định về Cloud trong tài liệu gốc thuộc về upstream. Quy trình phát hành tự động gốc đã được tắt để tránh tạo bản trùng.

Dùng Visual Studio 2022 x64, CMake Release, wxWidgets 3.3.2, Eigen 5.0.1, CGAL 5.6.3, Draco /MD và Python 3.12.13. Xem [quy trình build Windows](.github/workflows/build_windows_bridge.yml) và [hướng dẫn build](AGENTS.md). Biên dịch OrcaSlicer, OrcaSlicer_app_gui và slicer_linux_runtime, chạy target install. Gói ZIP dùng runtime WSL 2 của bản portable p6 gốc, các DLL Windows từ bản build và các preset đã sửa. Đường dẫn máy biên dịch trong chuỗi chẩn đoán đã được chuẩn hóa khi đóng gói. Dùng verify_runtime.ps1 với -PackageOnly để kiểm tra gói.
