# Session Status (WIP)

Bu dosya, çalışmanın geçici durum kaydıdır. Amaç, mevcut teşhis iyileştirmelerinin
son incelemeye kadar korunması ve doğrulanmamış noktaların açıkça işaretlenmesidir.

## Durum

- Teşhis iyileştirmeleri mevcut, son inceleme bekliyor.
- Önceki oturumda API zaman aşımıyla kesilen son düzeltme görevi
  (`AT+CGNSSPORTSWITCH=0,1` NMEA port yönlendirmesi ve özet satırı) bu
  oturumda tamamlandı.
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

## GNSS NMEA port yönlendirmesi — AT+CGNSSPORTSWITCH=0,1 (bu oturumda tamamlandı)

### Değişiklik

- `AT+CGNSSTST=1` (NMEA dinleme) komutundan **önce** artık
  `AT+CGNSSPORTSWITCH=0,1` gönderiliyor; böylece NMEA cümleleri ESP32'nin
  bağlı olduğu UART'a yönlendirilir.
- Komut sırası: `... -> AT+CGPSINFO -> AT+CGNSSINFO ->
  AT+CGNSSPORTSWITCH=0,1 -> AT+CGNSSTST=1 -> (sınırlı dinleme) ->
  AT+CGNSSTST=0`.
- Sonuç `diag::Report` içinde ayrı tutuluyor: `gnss_portswitch_supported`
  ve üç durumlu `gnss_portswitch`.
- Özet çıktısına ayrı bir satır eklendi:
  `GNSS NMEA port routing (AT+CGNSSPORTSWITCH=0,1)`.
  - OK -> **PASS**.
  - `ERROR`/reddedildi -> **UNKNOWN** (yanlış PASS verilmez); akış güvenli
    biçimde sürer ve NMEA yine de bu UART'a ulaşabilir.
  - Diğer/eksik yanıt -> **UNKNOWN**.
  - AT kanalı desenkron ise -> **SKIP** (ölçülmedi).
- Mevcut NMEA durdurma ve sınırlı bekleme davranışı korunuyor:
  `AT+CGNSSTST=0` her çıkış/hata yolunda ve son doğrulamada gönderilir;
  sınırlı dinleme penceresi (`GNSS_NMEA_LISTEN_MS = 30 s`) ile sınırlı hata
  tekrar döngüsü değiştirilmedi.

### Bu oturumdaki gerçek sonuçlar

- `platformio test -e native`: **99/99 test PASSED**
  (test_at_client 22, test_parsers 77).
- `platformio run -e esp32-s3-a7670e-4g`: **SUCCESS**
  (RAM %5.7 ≈ 18544/327680 B, Flash %9.3 ≈ 310949/3342336 B).
- **Donanım testi yapılmadı ve cihaza yükleme yapılmadı.** Yukarıdaki
  sonuçlar yalnızca host testleri ve derleme sonuçlarıdır; gerçek modem/GNSS
  davranışını doğrulamaz.

## Uzun süreli, sınırlı GNSS fix araması (bu oturumda tamamlandı)

### Değişiklik

- Tek bir **kesin mutlak zaman sınırı** kullanılıyor: GNSS'in açıldığı an +
  `GNSS_FIX_RETRY_BUDGET_MS` (10 dakika). Bu andan itibaren tüm GNSS testi
  (ilk CGPSINFO/CGNSSINFO, port anahtarı, 30 s NMEA dinlemesi ve uzun arama)
  aynı bütçeyi paylaşır.
- 30 saniyelik NMEA dinlemesi bittikten sonra fix yoksa GNSS **açık bırakılır**
  ve `AT+CGPSINFO` ile `AT+CGNSSINFO` yaklaşık `GNSS_FIX_ROUND_INTERVAL_MS`
  (30 s) aralıkla yeniden sorgulanır.
- Döngü **iki** bağımsız sınırla korunuyor: en fazla `GNSS_FIX_MAX_ROUNDS`
  (20) tur **ve** `millis()` tabanlı kesin son zaman. Her turun başında
  `deadline - millis()` kontrol edilir ve bekleme kalan süreye kırpılır;
  hiçbir koşulda sonsuz döngü oluşmaz.
- Her turda **tur numarası**, **geçen süre** ve **iki komutun supported/fix
  durumu** yazılır.
- Komutlardan biri doğrulanmış fix verirse arama **erken başarıyla** biter.
- AT hatası (ör. `ERROR`) durumunda tur UNKNOWN olarak raporlanır ve döngü
  güvenli biçimde sonraki tura devam eder; bir timeout kanalı desenkron
  işaretlerse arama durur (gecikmiş yanıt PASS olamaz).
- Koordinatlar hiçbir zaman yazdırılmaz; yalnızca "coordinates masked" gösterilir.
- NMEA akışı arama boyunca kapalı kalır (`AT+CGNSSTST=0`; satır meşgulse tekrar
  gönderilir) ve arama sonunda yeniden doğrulanır.
- Özete yeni satır eklendi: `GNSS 10-min fix search` -> PASS (fix bulundu),
  UNKNOWN (10 dk içinde fix yok; GNSS açık bırakıldı) veya SKIP (fix zaten
  vardı / AT kanalı desenkron olduğu için ölçülmedi).
- Modem/SIM/şebeke teşhisleri ve mevcut AT istemci davranışı değiştirilmedi.

### Bu oturumdaki gerçek sonuçlar

- `platformio test -e native`: **101/101 test PASSED**
  (test_at_client 22, test_parsers 79). `planFixRetry` için tur üst sınırı,
  zaman bütçesi ve bekleme kırpma testleri eklendi.
- `platformio run -e esp32-s3-a7670e-4g`: **SUCCESS**
  (RAM %5.7 ≈ 18544/327680 B, Flash %9.3 ≈ 312193/3342336 B).
- **Donanım testi yapılmadı ve cihaza yükleme yapılmadı.** Sonuçlar yalnızca
  host testleri ve derleme sonuçlarıdır.

## +CGNSSPWR güç durumu düzeltmesi ve gerçek donanım sonucu (2026-10-05)

### Düzeltme: +CGNSSPWR güç durumu ayrıştırıcısı

- Gerçek modem yanıtı `+CGNSSPWR: 1,0,1,0` temel alındı: **ilk alan**
  GNSS_Power_status'tur (0 = kapalı, 1 = açık); sonraki alanlar başka alt
  durumlardır ve güç durumu olarak **YORUMLANMAZ**.
- Ayrıştırma `parsers::parseGnssPowerState()` içine taşındı ve artık host
  testleriyle doğrulanıyor:
  - tek alanlı ve 2..4 alanlı geçerli yanıtlar desteklenir;
  - eksik satır, boş/sayı olmayan ilk alan, ilk alan 0/1 dışında veya
    desteklenmeyen alan sayısı (> 4) -> **UNKNOWN**.
- `diagnostics::parsePowerState()` artık bu test edilmiş ayrıştırıcıya delege
  ediyor; yanlış bir "açık/kapalı" sonucu üretilemez.

### Bu oturumdaki gerçek sonuçlar

- `platformio test -e native`: **106/106 PASSED** (test_at_client 22,
  test_parsers 84). `+CGNSSPWR` için 5 test eklendi:
  `1 -> ON`, `0 -> OFF`, `1,0,1,0 -> ON`, `0,1,1,0 -> OFF`, bozuk -> UNKNOWN.
- `platformio run -e esp32-s3-a7670e-4g`: **SUCCESS**
  (RAM %5.7 ≈ 18544/327680 B, Flash %9.3 ≈ 312425/3342336 B).

### Gerçek donanım sonucu (2026-10-05, COM3)

- **SIM READY**; PIN istenmedi.
- **Şebeke kayıtlı** (CREG/CGREG/CEREG).
- **Operatör: 28602**.
- **Sinyal: yaklaşık -63 dBm**.
- **GNSS güç açık** (`+CGNSSPWR: 1,0,1,0`), **port yönlendirme başarılı**
  (`AT+CGNSSPORTSWITCH=0,1`), **NMEA akışı başlatıldı/durduruldu**.
- NMEA'da **GGA, GSV ve RMC** görüldü; **17 uydu görünür, 0 uydu kullanıldı**.
- Ofis/pencere testinde **600 saniye içinde fix alınamadı** -> özette
  `GNSS 10-min fix search = UNKNOWN` (bu bir başarısızlık DEĞİLDİR).
- **Açık gökyüzü testi bekliyor.**
- Yorum: güç/port/NMEA yolları çalışıyor ve uydular görünüyor; sorun
  QUERY/yazılım değil, **uydu görünürlüğü/sinyal** türündedir.

## Kapsam Dışı / Not

- Bu kayıt bir doğrulama veya onay beyanı değildir; yalnızca çalışma durumunu
  belgeler.
- AT kanal politikası, pin/baud/flash ayarları bu görevde değiştirilmedi.
- Commit/push ve cihaz yüklemesi yapılmadı.
