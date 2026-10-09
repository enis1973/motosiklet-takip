# Session Status (WIP)

Bu dosya, çalışmanın geçici durum kaydıdır. Amaç, mevcut teşhis iyileştirmelerinin
son incelemeye kadar korunması ve doğrulanmamış noktaların açıkça işaretlenmesidir.

## Bugünkü oturum (2026-10-08) — HTTPS / TLS teşhisi (kanıtla sınırlı)

- **Gerçek HTTPS testi (cihazda):** tek `GET` (`+HTTPACTION`) sonucu **715**,
  uzunluk 0. SIMCom kılavuzu (§16.3.2) 715 = **"Handshake failed"** → **TLS
  handshake başarısız**. "unexpected HTTP status" veya HTTPS PASS **değildir**.
- **Context 0 (gerçek okuma):** sslversion=4, **authmode=0 (doğrulama yok)**,
  ignorelocaltime=1, negotiatetime=300, **CA yok**, **SNI=0**; modem saati
  **70/01/01,00:53:40+00** (ayarsız); depolanan sertifika sayısı 0.
- **GNSS zaman denemesi:** GNSS readiness/zamanı **120 saniyede doğrulanamadı**
  (geçerli UTC tarih/saat alınamadı).
- **Son sürüm (henüz donanımda denenmedi):** USB konsol üzerinden
  **`TIME_REQUEST` / `TIME:<epoch>`** akışı hazır. Firmware yalnız ESP32 USB seri
  girişinden okur (modem UART'ına veya serbest AT komutuna çevirmez); girdi
  uzunluğu/biçimi/beklemesi sınırlıdır; alınan epoch ile `AT+CCLK` ayarlanır ve
  **yakınlığı doğrulanır**; ardından context 1 (TLS1.2 + CA + SNI + server auth)
  ile **tek** HTTPS `GET`. **GNSS hazır olması şart değildir**; sabit tarih
  gömülmez; Wi-Fi/NTP yok.
- **Kök CA:** `motosiklet-takip.duckdns.org` canlı sertifika zinciri incelendi;
  kök **ISRG Root X2** (X1 DEĞİL), resmî Let's Encrypt kaynağından alındı
  (790 bayt, gömülü).
- **Test/derleme:** `pio test -e native` **211/211 PASSED**; her iki derleme
  (`esp32-s3-a7670e-4g-httpstest`, `esp32-s3-a7670e-4g`) **SUCCESS**.
- **Henüz tamamlanmadı / kanıtlanmadı:** (1) son USB saatli sürüm **yüklenmedi ve
  donanımda denenmedi**; (2) sertifika doğrulamalı HTTPS ve **CA/hostname
  doğrulaması** kanıtlanmadı (SNI açık olması hostname doğrulaması kanıtı
  DEĞİLDİR); (3) **haritada konum gönderimi** tamamlanmadı.
- **Yarın:** yükleme → saat betiğini aç → betik portu açtıktan sonra **fiziksel
  RESET** → HTTPS sonucunu oku.

## Bugünkü oturum (2026-10-09, COM5) — İlk gerçek konum gönderimi (gerçek donanım)

- **RSA karşılaştırma hedefi (cihazda):** `valid-isrgrootx1.letsencrypt.org`
  (RSA sertifikası, **ISRG Root X1** zinciri) → **HTTP 200**. Eski **ECDSA** hedefi
  (`motosiklet-takip.duckdns.org`, **ISRG Root X2** zinciri) → **710** (SSL
  oturumu başlatılamadı). İkisi de **aynı** doğrulama kurallarıyla sınandı
  (TLS1.2, authmode=1, SNI=1, ignorelocaltime=0); **doğrulama kapatılmadı**.
- **Sunucu (Oracle Caddy):** **RSA sertifikası / ISRG Root X1** zincirine geçirildi.
- **Uç nokta:** `/ingest` → yerel **OsmAnd (Traccar) 5055** portuna yönlendirildi;
  **5055 dışa açılmadı** (yalnız Caddy üzerinden erişilir).
- **Gerçek GNSS fix:** `tuareg660-01` için **~17 saniyede** doğrulanmış fix alındı.
- **Gönderim:** sunucu kökü **HTTP 200**, tek konum gönderimi **HTTP 200**;
  kullanıcı konumu **Traccar haritasında gördü**.
- **Davranış:** firmware **açılış başına tek** gönderim yapar (döngü yeniden
  göndermez).
- **Sınırlar / henüz tamamlanmadı:** (1) **USB saat desteği gerekiyor**
  (laptop'tan `TIME:<epoch>`); (2) **otomatik saat** ve **sürekli takip / bağımsız
  çalışma** henüz tamamlanmadı; (3) **hostname doğrulamasının negatif testi**
  (yanlış hostname/sertifikanın reddi) henüz yapılmadı.
- **Gizlilik:** bu kayıtta **gerçek koordinat veya sır yoktur**; yalnız fix
  var/yok, zaman ve gönderim sonucu raporlanır.
- **Kanıt sınırı:** "HTTP 200" **taşıma kabulüdür**; harita/sunucu kaydı cihaz
  dışında ayrıca doğrulandı. Doğrulamanın **negatif** kanıtı (yanlış
  sertifika/hostname reddi) henüz yoktur.

## Durum

- **Bu oturumda:** IoT SIM paket veri teşhisinin salt-okunur ilk aşaması
  (`AT+CGATT?`, `AT+CGDCONT?`, `AT+CGACT?`, `AT+CNACT?`) eklendi; APN değeri ve
  atanmış IP adresi logda maskeleniyor. Donanım testi/yükleme/commit yapılmadı.
- **Ayrıca (bu oturumda):** Gerçek veri erişimi için sınırlı bir HTTP transport
  testi eklendi. Yalnız `AT+CGATT?` attached **ve** en az bir `AT+CGACT?` context
  active ise çalışır; tek `GET`, gövde okunmaz, yalnız durum kodu + yanıt
  uzunluğu; her yolda `AT+HTTPTERM`.
- Teşhis iyileştirmeleri mevcut, son inceleme bekliyor.
- Önceki oturumda API zaman aşımıyla kesilen son düzeltme görevi
  (`AT+CGNSSPORTSWITCH=0,1` NMEA port yönlendirmesi ve özet satırı) bu
  oturumda tamamlandı.
- Gecikmiş AT yanıtı ve sayısal taşma düzeltmeleri önceki oturumlarda yapıldı;
  GNSS hız birimi ve isteğe bağlı ölçüm geçerliliği bu oturumda yapıldı.
- **Donanım testi ve yükleme yapılmadı.** Bu kayıt bir cihaz testi/onayı değildir.
- Önceki test sonuçları güncel dosyaların doğrulaması sayılmamalı; aşağıdaki
  sonuçlar yalnızca bu oturumda, bu çalışma kopyası üzerinde alınmıştır.
- **Son oturum (2026-10-06, COM5):** Koordinat kesri 1..6 basamağa genişletildi
  ve reddetme nedenleri koordinat-ücretsiz hale getirildi; çoklu constellation
  "satellites in view" toplamı benzersiz (constellation + PRN) tabloya taşındı.
  **Gerçek donanım testi ve COM5'e yükleme yapıldı; validated GNSS FIX alındı.**
  Ayrıntı, aşağıda `Kapsam Dışı / Not` öncesindeki bölümdedir.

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

## IoT SIM paket verisi teşhisi — salt-okunur ilk aşama (bu oturumda yapıldı)

### Kapsam

- Mevcut teşhise **yalnızca sorgulayan (salt-okunur)** yeni bir bölüm eklendi:
  `5b) Packet data / PDP context (READ-ONLY)`.
- Eklenen komutlar:
  - `AT+CGATT?` — paket veri şebekesine attach durumu.
  - `AT+CGDCONT?` — tanımlı PDP context'ler (context numarası + PDP türü +
    APN var/yok).
  - `AT+CGACT?` — PDP context aktiflik durumu.
  - `AT+CNACT?` — destekleniyorsa veri context durumu.
- **Yapılmayanlar (kapsam gereği):** APN yazma/değiştirme, PDP context
  etkinleştirme/kapatma, ping/DNS/HTTP/MQTT/Traccar bağlantısı. Hiçbir yazma
  komutu (`AT+CGDCONT=...`, `AT+CGACT=...`, `AT+CNACT=...`) gönderilmez.
- **Gizlilik:** APN değeri ve atanmış IP adresi logda gösterilmez.
  - Ayrıştırıcı APN değerini **saklamaz**; yalnızca "var/yok" bilgisini tutar.
  - `parsers::redactIpAddresses()` yeni redaksiyon zincirine bağlandı; noktalı
    dörtlü IPv4 adresleri artık **her log yolunda** maskelenir.
  - Yalnızca context numarası, PDP türü, APN var/yok ve attached/active durumu
    gösterilir.
- **Dürüstlük kuralları:**
  - Desteklenmeyen bir komutta dönen `ERROR` (ör. `AT+CNACT?`) -> **UNKNOWN**
    (yanlış PASS verilmez, "context pasif" de denmez).
  - Eksik/anlaşılmayan yanıt -> **UNKNOWN**; "detached" varsayımı yapılmaz.
  - AT kanalı desenkron ise kalan kontroller -> **SKIP**.
- **Sınırlı bekleme:** Tüm yeni komutlar mevcut sınırlı zaman aşımını kullanır
  (`AT_TIMEOUT_CMD_MS`, `AT_MAX_RETRIES`); bölüm her zaman sonlanır.
- Mevcut SIM, şebeke ve GNSS teşhisleri ile AT istemci davranışı değiştirilmedi.

### Kod değişiklikleri

- `src/parsers.h` / `src/parsers.cpp`:
  - `parseCgatt()`, `parseCgdcont()`, `parseCgact()`, `parseCnact()`
  - `findLines()` (çok satırlı yanıtlar için)
  - `maskApn()`, `maskIpAddress()`, `redactIpAddresses()`
- `src/diagnostics.h` / `src/diagnostics.cpp`:
  - `diag::runPacketData()` ve `Report` içine paket verisi alanları.
  - `runAll()` içinde şebeke ile GNSS arasına eklendi.
  - Özete 4 yeni satır: `Packet attach (AT+CGATT?)`,
    `PDP contexts (AT+CGDCONT?)`, `PDP active (AT+CGACT?)`,
    `Data context (AT+CNACT?)`; desenkron yolunda SKIP olarak listelenir.
  - `redact()` artık IP redaksiyonunu da uygular.
- `test/test_parsers/test_parsers.cpp`: 22 yeni test eklendi.

### Bu oturumdaki gerçek sonuçlar

- `platformio test -e native`: **128/128 PASSED**
  (test_at_client 22, test_parsers 106).
- `platformio run -e esp32-s3-a7670e-4g`: **SUCCESS**
  (RAM %5.7 ≈ 18544/327680 B, Flash %9.7 ≈ 324545/3342336 B).
- **Donanım testi yapılmadı, cihaza yükleme yapılmadı, commit/push yapılmadı.**
  Sonuçlar yalnızca host testleri ve derleme sonuçlarıdır; gerçek modem
  davranışını doğrulamaz.

## Sınırlı HTTP internet erişim testi (bu oturumda yapıldı)

### Kapsam ve ön koşullar

- IoT SIM'in **gerçek veri erişimini** doğrulayan küçük, **sınırlı** bir HTTP
  testi eklendi (`5c) Internet transport check (READ-ONLY HTTP status)`).
- Test **yalnızca** şu iki koşul birlikte sağlanınca çalışır:
  - `AT+CGATT?` = attached, **ve**
  - en az bir `AT+CGACT?` context active.
  - Koşullar sağlanmazsa test **çalıştırılmaz** (SKIP); hiçbir HTTP komutu
    gönderilmez ve PDP context **etkinleştirilmez**.
- APN yazma/değiştirme ve context etkinleştirme/kapatma **yapılmaz**.
- Sabit adres kullanılır: `http://example.com/`. IMEI, koordinat, APN veya başka
  kullanıcı verisi **gönderilmez**.
- HTTP yanıt gövdesi **modemden okunmaz ve ESP32 tarafından yazdırılmaz**
  (gövdeyi modem alır); yalnızca **durum kodu** ve **yanıt uzunluğu** ölçülür.

### Akış (her adım sınırlı)

1. `AT+HTTPINIT`
2. `AT+HTTPPARA="URL","http://example.com/"`
3. `AT+HTTPACTION=0` (tek GET)
4. `+HTTPACTION` URC'si en fazla `HTTP_URC_TIMEOUT_MS` (30 s) beklenir; yeni
   `waitForLine()` sonuç gelir gelmez **erken** döner (sonsuz bekleme yok).
5. HTTP durum kodu ve yanıt uzunluğu raporlanır.
6. **Her başarı/hata yolunda** `AT+HTTPTERM` gönderilir.

### Sonuç kuralları (dürüstlük)

- Geçerli HTTP durum kodu (100..599) -> **PASS** (taşıma çalışıyor).
- `status = 0` -> **FAIL**: istek HTTP yanıtı almadan başarısız oldu
  (muhtemelen DNS veya bağlantı hatası; `AT+HTTPACTION` ikisini ayırmaz).
- 30 s içinde `+HTTPACTION` yok -> **UNKNOWN (timeout)**: taşıma teyit edilemedi,
  **PASS değil**.
- `AT+HTTPINIT`/`AT+HTTPPARA` reddedilirse (ERROR) -> **UNKNOWN**; komut
  desteklenmiyorsa da UNKNOWN, yanlış PASS verilmez.
- AT kanalı desenkron ise -> **SKIP**.

### Kod değişiklikleri

- `src/parsers.h` / `src/parsers.cpp`: `HttpAction` + `parseHttpAction()`
  (`+HTTPACTION: <method>,<status>,<datalen>`; sayısal alanlar taşmaya karşı
  sınırlı doğrulanır).
- `src/at_client.h` / `src/at_client.cpp`: `waitForLine()` — istenen satır gelene
  kadar **sınırlı** okuma; erken döner, desenkron **latch'lemez**, komut göndermez.
- `src/diagnostics.h` / `src/diagnostics.cpp`: `diag::runHttpCheck()` ve
  `stopHttp()` ile `Report` alanları; `runAll()` içinde PDP ile GNSS arasına
  eklendi. Özete `Internet transport (HTTP)` satırı eklendi; desenkron yolunda
  SKIP olarak listelenir.
- `src/config.h`: `HTTP_TEST_URL`, `HTTP_URC_TIMEOUT_MS = 30000`.
- Testler: parser `+HTTPACTION` (7 test) ve AT-client `waitForLine` (5 test).

### Bu oturumdaki gerçek sonuçlar

- `platformio test -e native`: **140/140 PASSED**
  (test_at_client 27, test_parsers 113).
- `platformio run -e esp32-s3-a7670e-4g`: **SUCCESS**
  (RAM %5.7 ≈ 18544/327680 B, Flash %9.9 ≈ 332205/3342336 B).
- **Upload/commit/push yapılmadı; donanım testi yapılmadı.** Sonuçlar yalnızca
  host testleri ve derleme sonuçlarıdır; gerçek modem/DNS/HTTP davranışını
  doğrulamaz.

### Gerçek donanım sonucu (2026-10-05, COM3)

- `AT+CGATT?`: **attached**.
- `AT+CGDCONT?`: **cid 1 ve cid 8**, PDP türü **IP**, **APN present** (değer
  maskeli; gösterilmez).
- `AT+CGACT?`: **cid 1 ve cid 8 active**.
- `AT+CNACT?`: **desteklenmiyor / `[UNKNOWN]`** (ERROR döndü; yanlış PASS
  verilmedi).
- HTTP `GET http://example.com/`: **HTTP 200**, yanıt uzunluğu **577 bayt**
  (HTTP yanıt gövdesi modemden okunmadı ve ESP32 tarafından yazdırılmadı).
- `AT+HTTPTERM`: **başarılı**.
- **Internet transport = PASS.**
- **APN değiştirilmedi, PDP context etkinleştirilmedi** (tamamen salt-okunur).

Yorum: SIM'in **gerçek paket verisi internet erişimi** doğrulandı. Modem
attached; iki PDP context (cid 1 ve cid 8) APN ile tanımlı ve active; düz bir
HTTP `GET` genel bir sunucuya ulaştı ve **HTTP 200** döndü. Modem firmware
sürümü `AT+CNACT?` komutunu sunmuyor; ERROR döndü ve doğru biçimde `[UNKNOWN]`
olarak raporlandı (PASS değil).

## GNSS anten/sinyal gerçek donanım sonucu ve "with-signal" düzeltmesi (2026-10-05, COM3)

### Son doğrulanmış ölçüm (30 saniyelik NMEA/GSV, 2026-10-05, COM3)

- `AT+CVAUXS?`: **ON**.
- `AT+CVAUXV?`: **3000 mV**.
- `AT+CGNSSMODE?`: **3**.
- `AT+CGNSSNMEA?`: **1,0,1,1,1,0,0,0**.
- `AT+CGPSNMEARATE?`: **1**.
- NMEA'da **GGA=yes, GSV=yes, RMC=yes** görüldü.
- **8 uydu görüşte** (GPS=8, GLONASS=0, Galileo=0).
- **2 benzersiz uydu sinyal taşıyor** (`unique satellites with signal: 2`).
- **0 uydu fix için kullanıldı**; **fix yok**.
- `C/N0` **max/avg: 22/21 dBHz** (zayıf sinyal).
- 10 dakikalık sınırlı arama (önceki test): **19 tur / 600 saniyede fix oluşmadı**
  (arama kesin zaman sınırında durdu; sonsuz döngü yok).
- Yorum: **anten çalışıyor ve sinyal alıyor**, ancak ofis/pencere ortamında yalnızca
  **2 benzersiz uydudan zayıf sinyal** geldiği için fix oluşmuyor. Sorun QUERY/
  yazılım değil: GNSS sorguları ve NMEA akışı çalışıyor ve uydular görünüyor.
- **Eski `with-signal=60` tekrar sayım hatası düzeltildi ve cihazda `2` olarak
  doğrulandı.**
- **Ölçüm-farkındalıklı (measured-aware) Summary davranışı cihazda doğrulandı.**
- **Açık gökyüzü testi evde laptopla yapılacak.**

### Düzeltme: "satellites with a signal" benzersiz sayım hatası

- Gerçek çıktıda `satellites with a signal: 60` **yanlıştı**: aynı uydular
  tekrarlanan GSV çevrimlerinde **yeniden sayılıyordu** (8 uydunun ~7,5 çevrimi).
- Artık sinyalli uydular **benzersiz kimlik** (`constellation + PRN`) ile sayılır;
  aynı uydu birden çok GSV cümlesinde/çevriminde görülse de **bir kez** sayılır.
- BeiDou talker'ları (`GB`/`BD`) tek bir constellation anahtarına (`BD`) normalize
  edilir.
- Her benzersiz uydu için ölçüm boyunca görülen **en yüksek geçerli C/N0** saklanır;
  `max` ve `avg` bu benzersiz değerlerden hesaplanır. Daha düşük bir tekrar değeri
  maksimumu düşürmez.
- **Boş veya 0 C/N0 sinyal sayılmaz.**
- Sabit ve sınırlı bellek kullanılır (`NmeaSummary::kMaxSignalSats = 64`; dinamik
  veya sınırsız kayıt yok).
- Sinyalli benzersiz uydu sayısı, görüşteki benzersiz uydu sayısını **aşamaz**
  (yalnızca GSV'de görülen PRN'ler kaydedilir).
- Koordinatlar saklanmaz/yazdırılmaz; modem, SIM, PDP, HTTP, GNSS ve 10 dakikalık
  arama davranışları değiştirilmedi.

### Ölçüm-farkındalıklı Summary (gerçek testte doğrulandı)

- 10 dakikalık arama 19 tur / 600 saniye sürdü ve fix oluşmadı; buna rağmen önce
  ölçülen **PASS/FAIL/UNKNOWN** sonuçları Summary'de korundu ve sonraki bir durum
  nedeniyle **SKIP'e düşmedi** (yalnızca hiç çalıştırılmayan kontroller SKIP olur).

### Bu oturumdaki sonuçlar

- `platformio test -e native`: **157/157 PASSED** (test_at_client 27,
  test_parsers 130).
- `platformio run -e esp32-s3-a7670e-4g`: **SUCCESS**
  (RAM %5.7 ≈ 18544/327680 B, Flash %10.2 ≈ 342265/3342336 B).
- `git diff --check`: **temiz**.
- **Upload/commit/push yapılmadı.** Yukarıdaki sonuçlar host testleri ve derleme
  sonuçlarıdır; gerçek modem/GNSS davranışını yeniden doğrulamaz.

## Koordinat doğrulama + benzersiz in-view sayımı — gerçek donanım sonucu (2026-10-06, COM5)

### Kod değişiklikleri (bu oturumda)

- **Koordinat parser düzeltmesi:** `AT+CGPSINFO` / `AT+CGNSSINFO` için latitude
  `ddmm.mmmmmm`, longitude `dddmm.mmmmmm` biçiminde kesir artık **1..6 basamak**
  kabul edilir. Önceki 1..4 kısıtı, gerçek `3826.28853` gibi 5 basamaklı geçerli
  bir koordinatı yanlış reddediyordu.
- Derece/dakika aralık doğrulaması korunur: latitude `0..90`, longitude `0..180`,
  dakika `0..<60`; sınır derecede (90/180) dakika tam sıfır olmalıdır.
- **Mahremiyet:** Reddedilen bir koordinatın rakamları artık hiçbir reason/log/
  hata metnine konmaz; yalnızca genel bir neden kullanılır
  (`coordinate precision/range invalid`). Koordinatlar `Report` içinde tutulmaz
  ve Summary'de yazdırılmaz.
- **Çoklu constellation "satellites in view" toplamı:** Görüşteki uydular
  benzersiz `(constellation + PRN)` ile **tek sabit boyutlu tabloda** takip
  edilir; toplam ve GPS/GLONASS/BeiDou/Galileo sayıları bu tablodan türetilir.
  C/N0 boş/0 olsa bile geçerli PRN in-view sayılır; `GB`/`BD` tek BeiDou
  anahtarına normalize edilir; tekrarlanan GSV çevrimleri toplamı şişirmez ve
  `satellitesWithSignal <= satellitesInView` garanti edilir.

### Gerçek donanım sonucu (2026-10-06, COM5 — açık gökyüzü / pencere kenarı)

- **GNSS engine: READY** (`AT+CGNSSPWR=1` sonrası `+CGNSSPWR: READY!`).
- **`AT+CGPSINFO`: validated FIX** (koordinatlar maskeli; terminale koordinat
  yazılmadı). **5 basamaklı koordinat geçerli fix olarak kabul edildi.**
- **NMEA: GGA=yes, GSV=yes, RMC=yes.**
- **satellites in view: 25** → GPS=15, GLONASS=9, Galileo=1
  (çoklu constellation benzersiz toplamı cihazda doğrulandı: 15+9+1 = 25).
- **satellites used for fix: 10.**
- **unique satellites with signal: 16.**
- **C/N0 max/avg: 42/33 dBHz.**
- **NMEA fix: yes.**
- **GNSS antenna supply: ON / 3000 mV.**
- **10-minute fix search: SKIP** (fix zaten alınmıştı; arama çalıştırılmadı).
- Koordinatlar hiçbir log satırında gösterilmedi.
- **GNSS hazır-olma (readiness) akışı doğrulandı.**
- **Ayrı uyumluluk takibi (donanım arızası DEĞİL):** `AT+CGNSSINFO` boş olmayan
  bir payload döndürdü ancak mevcut parser geçerli bir
  `<lat>,<N/S>,<long>,<E/W>` quartet bulamadı. Bu, firmware'e özgü
  `AT+CGNSSINFO` biçimi için **ayrı bir parser uyumluluk incelemesi** olarak
  kaydedilir; **donanım GNSS arızası olarak yorumlanmaz** ve **doğrulanmış
  donanım fix sonucunu geçersiz kılmaz** (fix `AT+CGPSINFO` + NMEA üzerinden
  doğrulandı).

### Host testleri ve derleme (bu oturumda)

- `platformio test -e native`: **183/183 PASSED** (test_at_client 28,
  test_parsers 155). 5/6 basamaklı koordinat geçerliliği, 7 basamak reddi,
  aralık/sınır reddi, koordinat sızdırmama, `AT+CGNSSINFO` 5/6 basamak dörtlü
  bulma, GPS 5 + GLONASS 3 → toplam 8, tekrar çevrimde şişmeme, sinyalsiz PRN'in
  in-view ama with-signal olmaması ve `with-signal <= in-view` testleri eklendi.
- `platformio run -e esp32-s3-a7670e-4g`: **SUCCESS**
  (RAM %5.7 ≈ 18544/327680 B, Flash %10.3 ≈ 345057/3342336 B).
- **COM5'e yükleme yapıldı**; esptool dört flash bölgesinde de
  `Hash of data verified.` bildirdi.
- `git diff --check`: **temiz**.

## Kapsam Dışı / Not

- Bu kayıt bir doğrulama veya onay beyanı değildir; yalnızca çalışma durumunu
  belgeler.
- AT kanal politikası, pin/baud/flash ayarları bu görevde değiştirilmedi.
- Commit/push ve cihaz yüklemesi yapılmadı.
