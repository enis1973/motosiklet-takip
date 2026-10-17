# Sağlık (health) kontrol noktası — 2026-10-17

Kısa kayıt. Amaç: incelenen kaynak kodu ile cihazda bulunan son bilinen imajı
birbirinden ayırmak ve açık doğrulama işlerini işaretlemek.

## 1. Dal ve başlangıç noktası

- Dal: `wip/device-health-battery-phase1`
- Kontrol noktası öncesi HEAD: `7632ca2f2ef4d68d4ddc021e2996ff5fca45d73a`
- `main` dalına dokunulmadı; force/reset/clean/revert yapılmadı.

## 2. Kaynak kod tarafı (bu commit ile gelen)

Bu commit yalnız kaynak/test/config ve bu belgeyi içerir. Cihaza yükleme
yapılmadı, cihazla seri bağlantı kurulmadı.

### Yeni sağlık modülleri

- `src/health_report.h`, `src/health_report.cpp`
- `src/health_schedule.h`, `src/health_schedule.cpp`
- `src/health_send.h`, `src/health_send.cpp`
- `src/health_snapshot.h`, `src/health_snapshot.cpp`

### USERDATA / probe

- `src/userdata_probe.h`, `src/userdata_probe.cpp`

### Değişen mevcut kaynaklar

- `platformio.ini` (native kaynak filtresi + `-userdata-probe` ortamı)
- `src/at_client.h`, `src/at_client.cpp` (hassas komut maskesi: `sendSecret`)
- `src/config.h` (sağlık ve probe sabitleri; endpoint/host boş)
- `src/https_test.h`, `src/https_test.cpp` (deneysel USERDATA + fail-closed bariyer)
- `src/main.cpp` (probe tanı yolu)
- `src/position_report.h`, `src/position_report.cpp` (bariyer koruması)
- `src/tracker.h`, `src/tracker.cpp` (gözlem yazıcıları, sağlık zamanlayıcı, `AuthBlocked`)

### Testler

- `test/test_at_client/test_at_client.cpp`
- `test/test_https_test/test_https_test.cpp`
- `test/test_track/test_track.cpp`
- `test/test_health/test_health.cpp`
- `test/test_health_schedule/test_health_schedule.cpp`
- `test/test_health_send/test_health_send.cpp`
- `test/test_health_snapshot/test_health_snapshot.cpp`
- `test/test_userdata_probe/test_userdata_probe.cpp`

### Son doğrulama durumu (kaynak)

- Native host testleri: tek koşuda tümü geçti (494/494).
- `esp32-s3-a7670e-4g-track-fair` derlemesi: başarılı.
- `git diff --check`: temiz.

## 3. Cihaz tarafı (son bilinen imaj)

- Son bilinen yükleme kaydı: **2026-10-16 19:39:16**, imaj boyutu **434768 bayt**.
- Bu imaj bu commit ile **aynı değildir**; bu commit cihaza yüklenmedi.
- Daha eski 424816 baytlık kayıt güncel imaj olarak sunulmamalıdır.
- Bu oturumda cihaz okunmadı/bağlanılmadı; cihazdaki yazılım sürümü bu belge
  ile doğrulanmış sayılmaz.

## 4. Güvenlik durumu

- Sağlık gönderimi **varsayılan KAPALI** (`HEALTH_SEND_ENABLED=false`).
- Sağlık endpoint'i ve host'u **boş**; yapılandırılmadığında hiçbir AT baytı
  üretilmez ve durum `not_configured` olarak raporlanır.
- Üretimde sağlık taşıması **Blocked**: cihaz kimlik doğrulaması uygulanmadığı
  için ağ üzerinden istek gönderilmez.
- USERDATA/Authorization yolu **deneysel ve varsayılan kapalı**
  (`experimentalAuthorizedRequest=false`); hedef allowlist doğrulaması ve
  fail-closed bariyer korunur. Bariyer tetiklenirse tracker `AUTH_BLOCKED`
  adımında durur, kuyruk korunur, tekrar fırtınası yapılmaz.

## 5. Açık doğrulama işleri (donanım/sunucu gerekir)

1. **Endpoint doğrulaması**: gerçek sağlık URL/host/port değerleri
   doğrulanmadı; üretim değerleri tanımlanmadı.
2. **Auth doğrulaması**: cihaz kimlik doğrulama şeması (Authorization başlığı
   biçimi, uzunluk sınırı ve sunucu tarafı kabulü) doğrulanmadı.
3. **Modem USERDATA semantiği**: `AT+HTTPPARA="USERDATA"` başlığının oturumlar
   arasında kalıcılığı ve `AT+HTTPTERM` sonrası temizlenip temizlenmediği
   belgelenmemiş/doğrulanmamıştır. Bu nedenle varsayım yapılmaz.
4. **Probe çalıştırması**: `src/userdata_probe` yalnız yapılandırılmış bir
   hedefle çalışır; gerçek hedef doğrulanana kadar çalıştırılmadı.
5. **Cihaz imajı**: bu commit'in cihaza yüklenmesi ve kalıcılık/akış
   doğrulaması yapılmadı.

## 6. Kapsam dışı bırakılanlar

Sır içeren dosyalar, ham seri günlükleri, geçici yardımcı betikler, otomasyon
araçları ve editör ayarları bu commit'e dahil edilmedi.
