# probe-boot inceleme notları (mevcut kod/belge üzerinden)

## 1) 15 dk bütçe nerede denetleniyor?
`src/probe_boot.cpp` içinde **tek** denetim noktası var: `overBudget()` (başlangıç `started = now()`,
`elapsedMs(now(), started) >= plan.budgetMs`) ve yalnız **aşamalar arasında** çağrılır:

1. AT handshake sonrası, 2. GNSS UTC sonrası, 3. TLS provisioning sonrası, 4. PDP sonrası (probe öncesi).

**Bloklayan çağrıların timeout'ları kalan bütçeye göre KISALTILMAZ.** Her çağrı kendi sabit sınırıyla çalışır:
`Plan::commandTimeoutMs`, `gnssstime::Plan` alanları (`maxWaitMs` ≤ 10 dk, `readyWaitMs`, `probeTimeoutMs`, …),
`tlsctx::Plan` alanları (`commandTimeoutMs`, `promptTimeoutMs`, `certDownTimeoutMs`).

**Sonuç (dürüst sınır):** `budgetMs` **kaba bir üst geçit**tir; aşamalar arası toplam süre bütçeyi aşarsa durur, ama
**tek bir uzun aşama bütçeyi aşabilir** (ör. GNSS 10 dk + CA indirme). Yani "toplam süre asla 15 dk'yı geçmez"
garantisi **yoktur**; garanti edilen, **her yeni aşamaya geçmeden** bütçenin kontrol edilmesidir.
Bütçe aşılırsa açık gerekçe yazılır ve **USERDATA/HTTPACTION gönderilmez**.

## 2) "Yalnız R0" nasıl seçiliyor?
`userdataprobe::Plan` artık **açık** bir `Sequence` alanı taşır (`src/userdata_probe.h`):
- `Sequence::Full` (varsayılan) → **R0 → R1(A) → R2(B) → HTTPTERM/INIT → R3**
- `Sequence::BaselineOnly` → **yalnız başlıksız R0** (`step=0`); `run()` R0'dan sonra HTTPTERM edip
  döner, **USERDATA yazmaz**, R1/R2/R3'e **geçmez**.

Seçim `main.cpp`'de `appcfg::USERDATA_PROBE_BASELINE_ONLY` ile yapılır (false = Full, true = BaselineOnly).
Her mod **kendi run-id**'siyle çalıştırılmalıdır (aynı id'yi tekrarlamak iki koşuyu sunucu günlüğünde birleştirir).
Host testi bunu doğrular: `BaselineOnly` → **1** `AT+HTTPACTION`, `step=0` URL, **0** `USERDATA`, `A-/B-` yok, 1 HTTPINIT + 1 HTTPTERM.

## 3) "4G" DIP hangi güç hattını kesiyor?
- **Belgeli:** DIP **"4G"** = **A7670E modül beslemesi**, `OFF = modül kapalı`
  (`docs/hardware-verification.md` §3.1; kaynak: <https://docs.waveshare.com/ESP32-S3-A7670E-4G/FAQ>).
- **Doğrulanmamış:** bu anahtarın **hangi fiziksel hattı** (VBAT / load-switch / PWRKEY) kestiği resmî
  kaynakta **yazmıyor**; V1/V2 şemalarında farklı ağlar var (`GPIO33` ↔ `BAT_SET`, V2'de `PWRKEY` transistorü).
  Bu yüzden "DIP OFF tüm modem beslemesini keser" ifadesi **kanıtlanmış değildir**.
- Runbook'taki DIP adımı **tek seferlik manuel** bir işlemdir; **otomatik DIP/güç döngüsü tekrarı yoktur**
  (önceki sürümdeki "tekrarla" ifadesi kaldırıldı).
