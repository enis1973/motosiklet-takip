# Kontrollü cihaz testi — runbook (tek R0→R1→R2→R3)

Bu dosya **hazırlıktır**; bu aşamada port açılmadı, yedek okunmadı, upload/reset/güç döngüsü yapılmadı.

> **İnceleme ZIP'leri hakkında:** `docs/review/probe-boot-review-20261018.zip` ve
> `docs/review/health-probe-review-20261018.zip` **son iki düzeltmeyi İÇERMEZ**
> (1: zaten doğru saat yeniden yazılmadan kabul / 2: her istek için başarı = `status==200`).
> Bu belgedeki ve depodaki kaynak **güncel olandır**; ZIP'ler tarihsel anlık görüntüdür ve
> **yeniden üretilmeyecek**.

## 0) Sabitler
| Öğe | Değer |
|---|---|
| Hedef | `https://motosiklet-takip.duckdns.org/probe` |
| Host (allowed) | `motosiklet-takip.duckdns.org` |
| **run-id** | FullSequence **`2610210001`**, BaselineOnly **`2610210002`** (sıfır değil, benzersiz; `uint32` ve `^[1-9][0-9]{0,9}$` uyumlu; her mod kendi id'siyle) |
| Tanı imajı | `.pio/build/esp32-s3-a7670e-4g-userdata-probe/firmware.bin` — **356384 B**, sha256 `B3A2EF10817FA664D511217E9B93EE46534B69EE8B07D05481DB61CCC7B4C6C4` |
| **Dönüş imajı (güncel)** | `.pio/build/esp32-s3-a7670e-4g-track-fair/firmware.bin` — **456208 B**, sha256 `E56032106A54705607EDB6F7CB0177A7569198F554A25F6D6E377CBA53A518A7`, **fw `Oct 21 2026 17:16:28`**, kaynak kontrol noktası **`8ec8494`** |
| Sequence | `appcfg::USERDATA_PROBE_BASELINE_ONLY` — **false = Full** (R0→R1→R2→R3), **true = BaselineOnly** (yalnız başlıksız R0). Her mod için **YENİ run-id** zorunlu |
| Önkoşullar | İmaj artık KENDİSİ hazırlıyor: güvenilir GNSS UTC → **TLS context 2** (saat o UTC'den, CA varsa yeniden indirilmez, TLS1.2/authmode=1/SNI=1/ignorelocaltime=0 yeniden okunup doğrulanır) → attached + aktif PDP. Hepsi sağlanmazsa açık gerekçeyle durur ve **USERDATA/HTTPACTION göndermez** (`src/probe_boot.cpp`) |
| Gönderilen tek veri | `X-Moto-Probe: A-<run>` / `B-<run>`; **kimlik/token/koordinat yok** |
| Kaynak | [`src/config.h`](../../src/config.h) `USERDATA_PROBE_URL/HOST/RUN_ID` (yalnız bu diag env kullanır) |

Koşu **boot başına bir kez** çalışır (`runUserdataProbe()` setup'ta; döngü yok). Yeni koşu = yeni run-id (config değişir + yeniden derleme) **veya** yeni boot (aynı id ile ikinci kayıt grubu oluşur — karıştırmayın).

## 1) Ön koşullar (cihaz tarafı)
- Port **varsayılmaz**: `USB\VID_1A86&PID_55D3\5B90154829` eşleşmesinden çözülür.
- Port açılırken **reset olabileceği varsayılmaz**; DTR/RTS kapalı tutulur.
- Modem: `AT+CGATT?` = attached **ve** en az bir **aktif PDP** olmalı (probe bunları doğrular; yoksa hiçbir istek gitmez).
- **Bilinen sınır:** probe yolu modem saatini **set etmez**; modem saati eskiyse TLS handshake başarısız olabilir. Böyle bir hata **USERDATA kanıtı sayılmaz**.

## 2) ZORUNLU: ilk yazmadan önce tam flash yedeği (yerel)
Eşleşen dönüş paketi **yok**: 16 Eki 2026 19:39:16 / 434768 B imajın yerel kopyası **bulunamadı** (bkz. rapor). Bu yüzden:
```sh
# çip boyutunu ÖLÇ (varsayma)
esptool.py --port <PORT> flash_id

# tam okuma (repo DIŞINA), sonra bütünlük kanıtı
esptool.py --port <PORT> read_flash 0x0 0x1000000 "<yerel-yol>\flash-<YYYYmmdd-HHMM>.bin"
#   (0x1000000 = 16 MB; flash_id farklı bildirirse ÖLÇÜLEN boyutu kullan)
sha256sum "<yerel-yol>\flash-....bin"
esptool.py --port <PORT> verify_flash 0x0 "<yerel-yol>\flash-....bin"   # ya da ikinci okuma + hash karşılaştırması
```
- Yedek **repoya/pakete/GitHub'a eklenmez**; yalnız yerel, özel yolda tutulur.
- Yedek alınmadan **hiçbir yazma** yapılmaz.

## 3) Tanı imajını yaz (tek sefer)
```sh
pio run -e esp32-s3-a7670e-4g-userdata-probe --target upload --upload-port <PORT>
```
Yazma sonrası **tek** boot = **tek** koşu. Otomatik tekrar yok.

## 4) Konsol kanıtı (hazırlık + koşu, tek kısa oturum)
- Önce **`USERDATA probe BOOT PREPARATION (fail-closed)`** bölümü: `AT handshake / trusted GNSS UTC`, `clock verified / CA`, `TLS context / PDP`, `preparation stop reason`. Burada `NOT available / NOT verified / NOT ready` görülürse **koşu yapılmamıştır** (aşağıdaki R0..R3 satırları hiç çıkmaz).
- Saat/TLS/PDP hazır ise: `R0 … header=none/failed`, `R1 … header=set`, `R2 … header=set`, `R3 … header=none/failed`, `completed: yes`, `channel desynchronised: no`.
- `header=none/failed` ifadesi **"başlık yok"** ile **"başlık gönderilemedi"** ayrımını cihazda vermez → ayrımı **sunucu kayıtları** yapar (R0/R3 `probe_count=0` beklenir).
- `USERDATA_PROBE_BUDGET_MS` (15 dk) **aşamalar ARASINDA** denetlenir: her bloklayan çağrı kendi sabit timeout'uyla çalışır, bu yüzden tek bir uzun aşama bütçeyi aşabilir. Bütçe aşılırsa **yeni aşamaya geçilmez** ve **hiçbir USERDATA/HTTPACTION gönderilmez**. Gözlem süresini buna göre ayır; iş bitmemişse **başarı sayılmaz**; otomatik tekrar/ek boot yok.

## 5) Sunucu eşleme (aynı run-id)
`sudo tail -n 20 /var/lib/moto-probe/probe.jsonl` içinde **tek** run-id ile **4** kayıt beklenir:

| step | Beklenen kayıt | Anlam |
|---|---|---|
| 0 | `probe_count=0`, `probe_values=[]` | R0 baseline: istekte başlık yok |
| 1 | `probe_count=1`, `["A-<run>"]` | R1: sentetik A uygulandı |
| 2 | `probe_count=2`, `["A-<run>","B-<run>"]` (veya `1`/`["B-<run>"]`) | R2: B ile üzerine yazma |
| 3 | `probe_count` = ? | R3: HTTPTERM sonrası **gerçek gözlem** (0 = temizlendi, 1-2 = kalıntı) |

Yorum:
- **R3 `0`** → HTTPTERM sonrası temiz; **R3 `1/2`** → USERDATA kaldı (kanıt sunucu kaydıdır, HTTPTERM "OK" değil).
- **R0 `>0`** → koşudan **önce** modemde kalıntı vardı (bu bir bulgudur, hata değil).
- **MCU reseti USERDATA'yı temizledi VARSAYILMAZ**; bunu yalnız R0/R3 kayıtları söyler.

## 6) Belirsizlik kuralları (otomatik tekrar YOK)
Aşağıdakilerden biri olursa sonuç **“belirsiz”** yazılır, tekrar denenmez:
- `desynced=yes` veya AT handshake/preconditions FAILED,
- 4 kayıttan biri eksik/fazla, ya da aynı step iki kez,
- `completed=no`, süre aşımı, ya da gövdede `+HTTPACTION` yok,
- cihaz çıktısında step var ama sunucuda kayıt yok (ve tersi).

## 7) MODEM TEMİZLİĞİ ve takip imajına dönüş (varsayım YOK)

### 7.1 Neyin temizlik SAYILMADIĞI
- `AT+HTTPTERM` **kabul edilmesi** temizlik kanıtı **değildir** (etkisi doğrulanmamış).
- **MCU (ESP32) reseti** modemde kalan USERDATA'yı **temizlemez**: A7670E ayrı bir modüldür ve ESP32 resetinden etkilenmez.
- "Yeni boot'ta başlık görülmedi" tek başına temizlik kanıtı **değildir**; kanıt **başlıksız sunucu gözlemi**dir (aşağıda).

### 7.2 Donanımsal kapatma: belgeli olan ve OLMAYAN
- **Belgeli (Waveshare FAQ):** arkadaki **"4G" DIP anahtarı = A7670E *modül beslemesi***, **OFF = modül kapalı** — `docs/hardware-verification.md` §3.1, kaynak <https://docs.waveshare.com/ESP32-S3-A7670E-4G/FAQ>.
- **Belgeli OLMAYAN (doğrulanmadı):** anahtarın **hangi güç hattını** (VBAT / load-switch / PWRKEY) kestiği resmî kaynakta **yazmıyor**; V1/V2 şemalarında farklı ağlar var. Bu yüzden "DIP OFF modülün tüm beslemesini keser" ifadesi **doğrulanmamıştır**.
- **Tek seferlik MANUEL adım (otomatik tekrar YOK):** cihazı durdur → varsa pili sök → **"4G" DIP OFF**, ≥5 s → **ON** → besle → **tek** boot.
- Firmware modem gücünü **yazılımdan sürmüyor** (`MODEM_POWER_PIN = -1`), bu yüzden DIP tek yoldur; ancak etkisi §7.3'teki gözlemle doğrulanmadan "temiz" denmez.
- Runbook **hiçbir DIP/güç döngüsünü otomatik tekrarlamaz**; ikinci bir döngü gerekiyorsa bu **ayrı bir kullanıcı kararıdır**.

### 7.3 Temizliğin kanıtı — BaselineOnly modu
- Tanı imajı **açık** bir seçim taşır (`userdataprobe::Sequence`): `Full` = R0→R1→R2→R3, **`BaselineOnly` = yalnız başlıksız R0** (`step=0`). `BaselineOnly` **USERDATA yazmaz**, R1/R2/R3'e geçmez.
- Kullanım: `appcfg::USERDATA_PROBE_BASELINE_ONLY = true` + **YENİ run-id** ile diag imajını derle/yükle. Aynı run-id **tekrarlanmaz** (iki koşu sunucu günlüğünde birleşir).
- Sunucuda beklenen: **tek** kayıt, `step=0`, `probe_count=0`, `probe_values=[]`. `> 0` ise modemde kalıntı vardır (kanıt sunucu kaydıdır; cihaz iddiası değil).
- Not: `Full` modda da ilk istek R0'dır ama aynı koşuda A/B yazılır; **A/B yazmadan** gözlem için **BaselineOnly** kullanılmalıdır.

### 7.4 Dönüş sırası (güncel track-fair imajına)
> **Eski 16 MB tam flash yedeği geri YÜKLENMEZ:** o yedek 16 Eki 2026 imajını **ve o günkü NVS'yi**
> (boot sayacı / event log / run-state) geri getirir; güncel yazılım ve NVS **geçmişe döndürülmez**.
> Yedek yalnız yazma öncesi güvenlik kopyasıdır, dönüş planının parçası değildir.

1. Yukarıdaki **Dönüş imajı** satırındaki bin'i yaz: `pio run -e esp32-s3-a7670e-4g-track-fair --target upload --upload-port <PORT>`
   (yerel bin 456208 B / sha256 `E5603210…A518A7` doğrulandı).
2. Yazma çıktısındaki **"Hash of data verified."** satırlarını her bölge için kaydet (0x0 / 0x8000 / 0xe000 / 0x10000).
3. Tek reset; `LOG_DUMP` ile `firmware stamp` = **`Oct 21 2026 17:16:28`** ve `boot count` **artmış** olmalı.
4. **Damga farklıysa** dönüş yanlış imajdır → açıkça "dönüş = track-fair 456208 B DEĞİL" yaz; tahmin etme.
5. **NVS korunur:** boot sayacı/event log/run-state yedeğe dönmez; geri dönüş iddiası bu artan sayaçla kanıtlanır.
6. Modem tarafı: 7.2 uygulanıp 7.3'teki **R0 gözlemi** alınmadan "temiz modem" **iddia edilmez**; MCU reseti temizlik sayılmaz.

## 8) Bu görevde yapılmayanlar
Port açma, yedek okuma, upload/reset/güç döngüsü, sunucu değişikliği, commit/push — **hiçbiri yapılmadı**.
