# Session Status (WIP)

Bu dosya, çalışmanın geçici durum kaydıdır. Amaç, mevcut teşhis iyileştirmelerinin
son incelemeye kadar korunması ve doğrulanmamış noktaların açıkça işaretlenmesidir.

## Durum

- Teşhis iyileştirmeleri mevcut, son inceleme bekliyor.
- Son düzeltme görevi API zaman aşımıyla kesildi.
- Gecikmiş AT yanıtı ve sayısal taşma düzeltmeleri önceki oturumlarda yapıldı;
  GNSS hız birimi ve isteğe bağlı ölçüm geçerliliği bu oturumda yapıldı.
- **Donanım testi ve yükleme yapılmadı.** Bu kayıt bir cihaz testi/onayı değildir.
- Önceki test sonuçları güncel dosyaların doğrulaması sayılmamalı; aşağıdaki
  sonuçlar yalnızca bu oturumda, bu çalışma kopyası üzerinde alınmıştır.

## GNSS hız birimi ve isteğe bağlı ölçüm geçerliliği (bu oturumda yapıldı)

### Kaynak doğrulaması

- Birincil resmî belge: **A76XX Series GNSS Application Note, Version 1.03,
  2022.05.24** (`A76XX_Series_GNSS_Application_Note_V1.03.pdf`).
  - URL: <https://files.waveshare.com/wiki/A7670E-Cat-1-GNSS-HAT/A76XX_Series_GNSS_Application_Note_V1.03.pdf>
  - İlgili bölüm: **§5.2 "Get GPS fixed position information" (s.16-17)**,
    `AT+CGPSINFO` alan tablosu.
- Çapraz doğrulama: **A76XX Series AT Command Manual, Version 1.09**
  (`A76XX_Series_AT_Command_Manual_V1.09.pdf`), **§24.2.11 `AT+CGPSINFO`** ve
  **§24.2.12 `AT+CGNSSINFO`** Defined Values.
  - URL: <https://files.waveshare.com/wiki/A7670E-Cat-1-GNSS-HAT/A76XX_Series_AT_Command_Manual_V1.09.pdf>
- Doğrulanan birimler:
  - `<alt>` → "MSL Altitude. **Unit is meters.**"
  - `<speed>` → "Speed Over Ground. **Unit is knots.**"
  - `<course>` → "Course. **Degrees.**"
- **Sonuç:** `AT+CGPSINFO` hız alanı **knots**'tur; kod artık
  `km/h = knots × 1.852` dönüşümünü uygular.
- `<course>` için resmî belgelerde **sayısal bir aralık yayınlanmamıştır**
  (yalnızca "Degrees"); bu nedenle uydurma bir aralık uygulanmadı, yalnızca
  sonluluk doğrulanır.

### Kod değişiklikleri

- `parsers::GnssFix` içine ayrı geçerlilik bayrakları eklendi:
  `altitudeValid`, `speedValid`, `courseValid`. Bir değer yalnızca kendi bayrağı
  `true` iken anlamlıdır; eksik/bozuk alan **gerçek 0 olarak gösterilmez**.
- Hız dönüşümü (`parsers::kKnotsToKmh = 1.852`) yalnızca `speed >= 0` ve sonuç
  sonlu olduğunda geçerli sayılır; negatif hız reddedilir (konum korunur).
- İrtifa negatif olabilir (deniz seviyesi altı) ve geçerli sayılır.
- Seri çıktıda geçersiz isteğe bağlı ölçümler `unknown` olarak yazılır.
- Geçerli sıfır ölçüm (ör. duran motosiklet, 0.0 knots) geçerli kalır.
- İsteğe bağlı bir ölçüm eksik/bozuk diye geçerli konum reddedilmez.

### Bu oturumdaki gerçek sonuçlar

- `platformio test -e native`: **83/83 test PASSED**
  (test_at_client 18, test_parsers 65).
- `platformio run -e esp32-s3-a7670e-4g`: **SUCCESS**
  (RAM %5.7 ≈ 18544/327680 B, Flash %9.1 ≈ 302557/3342336 B).
- **Donanım testi yapılmadı ve cihaza yükleme yapılmadı.** Yukarıdaki sonuçlar
  yalnızca host testleri ve derleme sonuçlarıdır; gerçek modem/GNSS davranışını
  doğrulamaz.

## Kapsam Dışı / Not

- Bu kayıt bir doğrulama veya onay beyanı değildir; yalnızca çalışma durumunu
  belgeler.
- AT kanal politikası, pin/baud/flash ayarları bu görevde değiştirilmedi.
- Commit/push ve cihaz yüklemesi yapılmadı.
