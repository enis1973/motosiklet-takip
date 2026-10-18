# Kapanış kontrol noktası — 2026-10-18

Durum: **hazırlık tamam, gerçek cihaz deneyi BAŞLATILMADI.**
Dal: `wip/device-health-battery-phase1` (main'e dokunulmadı).

## 1) Doğrulanmış durum

| Konu | Durum |
|---|---|
| Son probe host testi | `test_userdata_probe` → **18/18 PASS** (15 korunan + 3 yeni regresyon) |
| Probe derlemesi | `pio run -e esp32-s3-a7670e-4g-userdata-probe` → **SUCCESS** |
| Probe imajı | **356384 B**, sha256 `B3A2EF10817FA664D511217E9B93EE46534B69EE8B07D05481DB61CCC7B4C6C4` |
| `git diff --check` | temiz (yalnız LF→CRLF bilgi uyarıları) |
| Gerçek modem deneyi | **YAPILMADI** — USERDATA/HTTPACTION kanıtı yok, TLS 715 hâlâ açık |
| Oracle `/probe` | **yalnız sentetik** probe servisi kurulu (127.0.0.1:18099, Caddy `handle /probe`) |
| Oracle `/health` | **KAPALI** — `respond "auth-not-configured" 403` (fail-closed) |
| Cihaza yazma | Tanı imajı **yazılmadı**; cihazdaki mevcut takip imajı **çalışır bırakıldı** |
| Flash yedeği | Doğrulanmış tam yedek (16 MB, NVS dahil) **repo dışında** tutuluyor; yeniden okunmadı |

## 2) Bu turda kapanan iki kod düzeltmesi

1. **Saat doğrulaması** (`src/probe_boot.cpp`): modem saati zaten *usable* ve güvenilir GNSS
   UTC'sine **≤ 900 s** yakınsa **yeniden yazılmadan** kabul edilir; yazma yolunda
   `clockWritten && clockWriteOk && clockAfterUsable && clockVerifiedClose` aynen korunur.
   Yakınlık **iki yolda da** zorunludur. `clockAfterUsable` tek başına yeterli değildir.
2. **İstek başarısı** (`src/userdata_probe.cpp`): gerçek probe endpoint'i için başarı
   koşulu **`status == 200`**. R0; 715 / 503 / ayrıştırılamaz sonuçla biterse **hiç USERDATA
   yazılmadan** durulur; `BaselineOnly` başarısız R0'da `completed=true` **vermez**.
   Desync sonrası komut göndermeme kuralı korunur; kabul edilen `AT+HTTPTERM`
   **temizlik kanıtı sayılmaz** (gerekçe metni bunu açıkça yazar).

## 3) Açık konular

- **GNSS sapması**: park hâlinde konum/HDOP sapmasının kök nedeni kanıtlanmadı.
- **TLS 715**: A76XX TLS handshake hatasının kök nedeni (5 olay / 2 adet 200 araya girmiş,
  5 s → 300 s artan backoff) hâlâ **açık**; gerçek modem kanıtı gerekir.
- `DEVICE-RUNBOOK.md` §1'deki "probe modem saatini set etmez" ifadesi bu imaj için **eskidir**
  (imaj artık GNSS UTC'sinden saati doğrulayıp gerekirse yazar); bu kontrol noktasında
  kapsam dışı bırakıldı.
- İnceleme ZIP'leri (`docs/review/probe-boot-review-20261018.zip`,
  `docs/review/health-probe-review-20261018.zip`) **son iki düzeltmeyi içermez**;
  güncel kaynak depodur. Yeniden ZIP üretilmeyecek.

## 4) Sonraki iş (tek kontrollü koşu)

1. **FullSequence** ile tek koşu (tek run-id, tek boot).
2. Gerekirse **ayrı run-id** ile **BaselineOnly** (yalnız başlıksız R0) koşusu.
3. **Doğrulanmış takip imajına dönüş** (yedekten geri yazma; NVS de yedeğe döner).

Bu adımların hiçbiri bu kontrol noktasında başlatılmadı; port açılmadı, upload/reset/güç
döngüsü ve sunucu değişikliği yapılmadı.
