# คู่มืออัปโหลดเฟิร์มแวร์ (USB และ OTA) ตั้งแต่เริ่ม

คู่มือนี้พาตั้งเครื่องใหม่จนอัปโหลดโค้ดลง gateway และ node ได้ ทั้งผ่านสาย USB และผ่าน Wi-Fi (OTA)

## 1. ติดตั้งโปรแกรม (ทำครั้งเดียว)

1. ติดตั้ง [VS Code](https://code.visualstudio.com/)
2. ใน VS Code เปิด Extensions (Ctrl+Shift+X) ค้นหา **PlatformIO IDE** แล้วกด Install รอจนติดตั้งเสร็จ แล้วรีสตาร์ท VS Code
3. ติดตั้ง [Git](https://git-scm.com/download/win)
4. ถ้าเสียบบอร์ดแล้วไม่ขึ้น COM port ให้ติดตั้งไดรเวอร์ USB ของบอร์ด (CP210x หรือ CH340 แล้วแต่รุ่นบอร์ด)

## 2. ดึงโค้ด

```powershell
git clone https://github.com/PongsakornSa/Embed-UltraSmooth.git
cd Embed-UltraSmooth
```

ใน VS Code ให้เปิดโฟลเดอร์ `gateway` หรือ `node` (File > Open Folder) ทีละโปรเจกต์

## 3. ใส่ค่าลับ (secrets)

ค่าลับไม่อยู่ใน GitHub ต้องขอจากเจ้าของ repo ทางแชทส่วนตัว ห้ามส่งในกลุ่มหรือ commit ขึ้น GitHub

1. คัดลอก `gateway/include/secrets.example.h` เป็น `gateway/include/secrets.h`
2. เติมค่าใน `secrets.h`: `WIFI_SSID`, `WIFI_PASSWORD`, ค่า NETPIE, Discord webhook และ `OTA_PASSWORD`

node ใช้ไฟล์ `secrets.h` ตัวเดียวกันนี้ (ใช้ Wi-Fi และ `OTA_PASSWORD`) จึงไม่ต้องสร้างแยก

`secrets.h` ถูก git-ignore ไว้แล้ว ถ้า `git status` แสดงไฟล์นี้ แปลว่ามีอะไรผิดพลาด ห้าม commit

## 4. อัปโหลดครั้งแรกผ่านสาย USB

บอร์ดใหม่ต้องอัปโหลดผ่าน USB ก่อน 1 ครั้ง หลังจากนั้นค่อยใช้ OTA ได้

1. เสียบบอร์ดเข้าคอมด้วยสาย USB ที่ส่งข้อมูลได้ (สายชาร์จอย่างเดียวจะไม่ขึ้น COM port)
2. ดูเลข COM ใน Device Manager > Ports หรือรัน `pio device list`
3. ถ้าเสียบหลายบอร์ดพร้อมกัน ให้คัดลอก `platformio_local.ini.example` เป็น `platformio_local.ini` ในโฟลเดอร์ `gateway` หรือ `node` แล้วแก้เลข COM ให้ตรง
4. สั่งอัปโหลด

**gateway:**
```powershell
cd gateway
pio run -e gateway -t upload
```

**node out-01** (DHT22 + MQ):
```powershell
cd node
pio run -e node_out01 -t upload
```

**node out-02** (KY-037 เสียง):
```powershell
cd node
pio run -e node_out02 -t upload
```

ถ้าขึ้น `Connecting........` ค้าง ให้กดปุ่ม **BOOT** บนบอร์ดค้างไว้จนเริ่มอัปโหลด

ดู log ของบอร์ด: `pio device monitor` (ความเร็ว 115200)

## 5. อัปโหลดผ่าน Wi-Fi (OTA)

เงื่อนไข:
- คอมต่อ Wi-Fi วงเดียวกับบอร์ด (hotspot ของกลุ่ม)
- บอร์ดเคยอัปโหลดผ่าน USB มาแล้ว และกำลังเปิดอยู่
- รู้ IP ของบอร์ด ดูได้จาก serial log ตอนบูต หรือจากหน้าตั้งค่า hotspot บนมือถือ

### วิธี A: ผ่านเว็บเบราว์เซอร์ (ใช้ได้กับ gateway เท่านั้น ง่ายสุด)

1. build ไฟล์:
   ```powershell
   cd gateway
   pio run -e gateway
   ```
   ได้ไฟล์ `gateway/.pio/build/gateway/firmware.bin`
2. เปิด `http://<IP ของ gateway>/update` เช่น `http://10.193.255.245/update`
3. ล็อกอินด้วย user `admin` รหัสผ่านคือค่า `OTA_PASSWORD` ใน `secrets.h`
4. เลือก `firmware.bin` แล้วกดอัปโหลด รอให้ขึ้นว่าสำเร็จ บอร์ดจะรีบูตเอง

### วิธี B: ผ่าน PlatformIO (ใช้ได้ทั้ง gateway และ node)

1. สร้างหรือแก้ไฟล์ `platformio_local.ini` (ไฟล์นี้ถูก git-ignore) ใส่ IP ของบอร์ด

   `gateway/platformio_local.ini`:
   ```ini
   [env:gateway_ota]
   upload_port = 10.193.255.245
   ```

   `node/platformio_local.ini`:
   ```ini
   [env:node_out01_ota]
   upload_port = 10.193.255.112

   [env:node_out02_ota]
   upload_port = 10.193.255.120
   ```
   IP อาจเปลี่ยนเมื่อ hotspot แจก IP ใหม่ ถ้าอัปโหลดไม่ได้ให้เช็ค IP ก่อน

2. ตั้งรหัส OTA ใน PowerShell หน้าต่างที่จะใช้สั่งอัปโหลด ค่านี้หายเมื่อปิดหน้าต่าง:
   ```powershell
   $env:GW_OTA_PASSWORD = "<ค่า OTA_PASSWORD จาก secrets.h>"
   ```

3. สั่งอัปโหลด

   ```powershell
   cd gateway
   pio run -e gateway_ota -t upload
   ```
   ```powershell
   cd node
   pio run -e node_out01_ota -t upload
   ```
   ```powershell
   cd node
   pio run -e node_out02_ota -t upload
   ```

สำเร็จจะเห็น `Result: OK` และ `[SUCCESS]` บอร์ดจะรีบูตเองภายในไม่กี่วินาที

## 6. แก้ปัญหาที่เจอบ่อย

| อาการ | วิธีแก้ |
|---|---|
| `No response from device` | IP ผิด, คอมอยู่คนละ Wi-Fi กับบอร์ด หรือบอร์ดค้าง ให้กดปุ่ม EN ที่บอร์ดแล้วลองใหม่ |
| `Authentication Failed` | `GW_OTA_PASSWORD` ไม่ตรงกับ `OTA_PASSWORD` ที่อยู่ในบอร์ด |
| ไม่ขึ้น COM port | เปลี่ยนสาย USB (สายชาร์จอย่างเดียวใช้ไม่ได้) หรือติดตั้งไดรเวอร์ |
| `secrets.h: No such file` | ยังไม่ได้ทำขั้นตอนที่ 3 |
| อัปโหลดล้มกลางทาง | บอร์ดยังรันเฟิร์มแวร์เดิม ไม่พัง ลองใหม่ได้เลย |

ห้ามถอดไฟบอร์ดระหว่างอัปโหลด
