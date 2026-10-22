# Positionless health receiver — yerel paket (kurulmadı, dışa açık kabul yolu YOK)

Cihazın **konumsuz** sağlık raporunu kabul edecek en küçük yerel servis + testleri.
Bu görevde **sunucuya kurulmadı, Caddy'ye eklenmedi, cihaz/port/upload yapılmadı.**

## 1) Neden bu tasarım
| Gereksinim | Nasıl karşılanıyor |
|---|---|
| **Konumsuz kabul** | `lat/lon/latitude/longitude/alt/speed/...` anahtarları **400 `position-not-allowed`**; kayıt gövdesinde koordinat alanı hiç yok |
| **Gerçek auth kesinleşmeden açık kabul yolu yok** | `--auth-mode closed` **varsayılan**: her istek **403 `auth-not-configured`**, hiçbir şey yazılmaz. Caddy snippet'i artık kuruluma hazır `reverse_proxy`'dir; kapı **servistedir** ve snippet'te tek satırlık `respond 403` **mute** seçeneği durur |
| **Cihaza özel kimlik** | **Tam olarak BİR** `X-Moto-Auth` başlığı. Eksik → **403 `auth-missing`**, fazla uzun → **403 `auth-too-long`**, **çift başlık** (aynı değerle bile) → **403 `auth-duplicate`** — ilk değere sessizce katlanmaz. Yanlış kimlik / başka cihazın kimliği / bilinmeyen cihaz → **aynı 403 `auth-rejected` gövdesi** (varlık oracle'ı yok). Karşılaştırma **`hmac.compare_digest` = sabit süreli**; bilinmeyen id'de de **tek karşılaştırma** yapılır |
| **İptal / yenileme** | Dosyayı yeniden yaz + **SIGHUP** (`sudo systemctl reload moto-health`) → harita **yeni bir dict'e** kurulup **atomik** takas edilir. Dosya okunamaz/bozuksa `reload` **False** döner ve **önceki harita yürürlükte kalır** (asla "hepsini kabul et"e düşmez). Servis yeniden başlatılmaz |
| **Token URL/kod/günlükte yok** | Kimlik **yalnız header** (`X-Moto-Auth`); query'de `token/auth/key/...` görülürse **400 `auth-in-query`**; günlük/state içinde token **hiç yazılmaz**; kimlik dosyası **SHA-256 özet** tutar (düz metin yok) ve **64 hex** olmayan satır **yok sayılır** |
| **Günlük hijyeni** | Erişim günlüğü kapalı (`log_message` → hiç yazmaz, query yankılanmaz); hata satırları **sabit ve değersiz** (`health: request-error`); yakalanmamış istisnada **yalnız istisna tipi** yazılır (`request-failed type=...`), traceback/istek satırı/başlık değeri **yazılmaz** |
| **Sunucu alım zamanı ≠ cihaz zamanı** | `server_received_utc/epoch` = **sunucu saati** (tek yetkili "son haberleşme"); `device_utc` = cihazın iddiası, **`device_reported`** etiketli; `device_last_position_utc` = cihazın **kendi son başarılı gönderimi**, ayrı alan ve **`device_reported`** / `absent` etiketiyle. `utc`'den türetilmez, Traccar/DB'den okunmaz |
| **Doğrulama + boyut sınırı** | whitelist anahtar seti (cihaz serializer'ı + `lp`/`lp_http`), `v=1`, `id` formatı, değer ≤64 B ve karakter seti, query ≤2048 B (**414**), değer aşımı **413**, header 32/4096 B, path **tam** `/health` |
| **Cihaz şeması uyumu** | `buildQuery()` **37 anahtarın tamamını** her raporda üretir ve hepsi whitelist'te; `id` sınırı cihazla aynı (**64**) ve karakter seti `urlEncode`'un kodlamadığı küme (`A-Za-z0-9._~-`); **çözülmüş** değerler yazdırılabilir ASCII'nin tamamını kabul eder (kontrol karakteri, `"`, `\` hariç) çünkü serializer her baytı yüzde-kodlayabilir. Sınırlar `health_report.h` sabitleriyle test edilir (`kMaxQueryLen 512`, `kMaxFirmwareLen/kMaxReasonLen 64`) |
| **Sınırlı saklama** | cihaz başına JSONL **0600**, `--max-lines 2000` → aşınca son **1000** satır; ayrıca atomik `state-<id>.json` |
| **Redirect yok** | yalnız 200/400/403/404/405/413/414; 3xx testte FAIL |
| **Loopback only** | `127.0.0.1` bind + peer kontrolü |
| **Eşzamanlılık** | kayıt başına **tek kilit**: `append + trim + state` tek kritik bölüm → eşzamanlı yazmada kayıp yok, satır sayısı cap'i aşamaz |
| **Yavaş/eksik istek** | `--read-timeout` (varsayılan 5 s) + `--max-workers` (varsayılan 8); doygunlukta **503**, worker serbest kalır |
| **POST/gövde** | yalnız `GET`; `POST/PUT/DELETE` → **405** ve **hiçbir kayıt yazılmaz** (eksik gövde asla başarı sayılmaz) |

## 2) Dosyalar
- [`health_service.py`](health_service.py) — servis (stdlib, bağımlılıksız)
- [`caddy/health.snippet`](caddy/health.snippet) — **kuruluma hazır** `handle /health { reverse_proxy 127.0.0.1:18098 }` (tam yol), header **passthrough**, günlük filtresi + mute/geri dönüş adımları
- [`systemd/moto-health.service`](systemd/moto-health.service) — şablon (`--auth-mode closed`, `ExecReload=SIGHUP`), kurulmadı
- [`tests/test_health_service.py`](tests/test_health_service.py) — kimlik/iptal/günlük/saklama host testleri
- [`tests/test_schema_compat.py`](tests/test_schema_compat.py) — **gerçek serializer'a bağlı** şema uyumluluk testleri (`health_report.cpp`/`.h` okunur)

## 3) Yerel doğrulama
```bash
python -m unittest discover -s deploy/health-service/tests -v     # 52 test
```
**Şema uyumluluğu gerçek serializer'a bağlıdır**: [`tests/test_schema_compat.py`](tests/test_schema_compat.py) anahtar kümesini/sırasını
`src/health_report.cpp`'ten, sınırları `src/health_report.h`'ten **okur**; altın query'ler `buildQuery()`'nin ürettiği **tam wire form**tur
(dolu snapshot + tümü `unknown`/`never` olan taze cihaz). Altın query'lerin anahtar **sırası** serializer'dan okunan sıraya eşitlenir,
whitelist'in serializer + `lp`/`lp_http` dışında **genişlemediği** ayrıca doğrulanır. Firmware'e alan eklenir/yeniden adlandırılırsa
test **kırılır** — istenen davranış budur.
Kapsam (52 test): closed modun **her şeyi** reddetmesi; geçerli raporun kabulü; **iki saatin ayrı** tutulması; `lp` **ve** `utc` yoksa `absent` etiketi (uydurma yok); yanlış/eksik/**çift**/**fazla uzun** kimlik; bilinmeyen cihaz ile yanlış kimliğin **ayırt edilememesi**; **kimliğin cihaz id'sine bağlı** olması; **yenileme** (eski token 403, yeni token 200) ve **iptal** (boş dosya → hepsi 403) **restart olmadan**; **başarısız reload'ın önceki haritayı koruması** ve **iptalin uygulanmadığının operatöre açıkça bildirilmesi** (başarı diye raporlanmaması); bozuk özet satırlarının **yok sayılması**; query'de auth anahtarı; konum anahtarları; bilinmeyen/çift anahtar; şema/id eksikliği; 414/413; tam yol (`/healthz`, `/health/x` → 404); GET dışı → 405; retention; token'ın log/state/stderr'e **hiç** yazılmadığı (bozuk istek satırı ve işleyici hatası dâhil); kimlik dosyasının yalnız özet tuttuğu; **36 eşzamanlı raporda kayıp yok**; **burst sonrası cap aşımı yok + state yarım yazılmıyor**; **takılı POST 405 ile hızlı reddediliyor ve normal GET bloklanmıyor**; **serializer'ın dolu ve `unknown`/`never` query'leri kabul ediliyor**, `fw` boşlukları/`id` 64 sınırı/64 B sebep metni doğrulanıyor.

> Bu testler **host** kanıtıdır: modem, TLS, Caddy veya sunucu davranışı **kanıtlanmış değildir**.

## 4) Kurulum (SONRA; bu görevde yapılmadı)
```sh
sudo useradd --system --home /var/lib/moto-health --shell /usr/sbin/nologin moto-health
sudo install -d -m 0700 -o moto-health -g moto-health /var/lib/moto-health
sudo install -d /opt/moto-health && sudo cp health_service.py README.md /opt/moto-health/
sudo cp systemd/moto-health.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable --now moto-health   # auth_mode=closed
ss -ltn | grep 18098        # yalnız 127.0.0.1
```

**Adım 2 — kimlik (bu paketle hazır, kurulum ayrı turda).** Kimlik dosyası **yalnız özet** tutar;
token'ı **operatör** temin eder, bu depo/config/query **hiçbir zaman** token içermez:
```sh
sudo install -d -m 0700 /etc/moto-health
# Operatörün sağladığı token'ın YALNIZ sha256 özeti yazılır (düz metin dosyaya girmez):
printf '%s %s\n' "<device-id>" "$(printf '%s' "<token>" | sha256sum | cut -d' ' -f1)" \
  | sudo tee /etc/moto-health/credentials >/dev/null
sudo chmod 0600 /etc/moto-health/credentials && sudo chown root:root /etc/moto-health/credentials
# unit'te: --auth-mode credential-file --credential-file /etc/moto-health/credentials
#          + ReadOnlyPaths=/etc/moto-health   (systemd dosyasındaki STEP 2 notu)
sudo systemctl daemon-reload && sudo systemctl restart moto-health

# İPTAL / YENİLEME (restart yok, kesinti yok):
sudo systemctl reload moto-health          # = SIGHUP, dosya yeniden okunur
```
Caddy: `caddy/health.snippet` bloğunu **catch-all'dan önce** ekle (tam `/health`, `reverse_proxy 127.0.0.1:18098`);
`caddy validate` **kopya** üzerinde; `/ingest*` ve catch-all satırları **birebir** kalmalı. Site bloğunda bir `log`
direktifi **varsa** `request>headers>X-Moto-Auth delete` filtresini ekle; yoksa erişim günlüğü zaten yazılmıyor.
Caddy `X-Moto-Auth`'a **dokunmaz** (eklemez/silmez/ezmez); token Caddyfile'a asla yazılmaz.

**Sunucu erişimi (bu makineden SALT OKUNUR doğrulandı, 2026-10-22):**
`ubuntu@130.110.13.135`, `StrictHostKeyChecking=yes` (host anahtarı doğrulandı, kapatılmadı), anahtar
`C:\Users\Enis\Desktop\Enis\takip cihazı\ssh-key-2026-10-06.key` (yalnız bu yol, `IdentitiesOnly=yes`).
Sonuç: `id -un`=**ubuntu**, `hostname`=**traccar-server**, `uname -r`=**6.8.0-1062-oracle**, `sudo -n true` → **rc=0**.
Anahtar içeriği yazdırılmadı. Instance adı **traccar-server**, **1 GB RAM**; bu yüzden iki servis de
stdlib/tek süreç ve düşük bellekli tutuldu (`--max-workers` varsayılanı 8, JSONL saklama sınırlı).
**Kurulum / reload / port / Caddy doğrulaması yapılmadı** (bu turun kapsamı dışı).

## 5) Kaldırma / geri dönüş
```sh
sudo systemctl disable --now moto-health
sudo rm -f /etc/systemd/system/moto-health.service && sudo systemctl daemon-reload
sudo diff -u /tmp/Caddyfile.orig /etc/caddy/Caddyfile   # fark SADECE /health bloğu
sudo cp /tmp/Caddyfile.orig /etc/caddy/Caddyfile && sudo systemctl reload caddy
sudo rm -rf /var/lib/moto-health /opt/moto-health
```
`/ingest` → 5055 ve Traccar bu işlemlerden etkilenmez.

## 6) Engelli kalanlar (bilerek)
1. **Gerçek token'ın üretilmesi/dağıtımı** — paket yalnız **şema** ve **özet** tarafını tanımlar; token operatör tarafından
   üretilir ve cihaza **bant dışı** verilir. Depoda/config'de/query'de/günlükte token **yok**.
2. **Kurulum ve canlı doğrulama** (servis, boş port, canlı Caddy, kaynak/CPU) — **yapılmadı**. SSH + `sudo -n` erişimi
   artık **doğrulandı** (§4), yani engel erişim değil **kapsam**: bu turda sunucuda hiçbir komut çalıştırılmadı.
3. **Cihaz tarafı**: `HEALTH_*` sabitleri doldurulmadı. **Kapı `credentialProvider`'dır**: 4c43c9e ile
   [`health_send.h`](../../src/health_send.h) gereği **çalışma zamanı kimlik sağlayıcısı yoksa** production girişi
   **tek bir AT baytı** göndermez ve **Blocked** döner; endpoint/boolean bunu açmaz. (Bu, `transport == nullptr`
   ile ilgili **eski** açıklamanın yerini alır: enjekte edilen transport bir *test* dikişidir, üretim kapısı kimlik sağlayıcıdır.)
4. **`device_last_position_utc` şu an hep `absent`** — `buildQuery()` mutlak bir "son konum zamanı" alanı **üretmez**
   (yalnız `send_age_s` yaşını verir); kabul edilen `lp`/`lp_http` anahtarları ileriye dönük hazırdır. Yani cihazın
   bildirdiği son konum zamanı, cihaz şeması genişleyene kadar **sunucuda boş kalır** — uydurulmaz. Firmware kapsamı
   büyütülmedi.
5. **Şema uyumu KAPANDI** (kimlik + query): `buildQuery()`'nin 37 anahtarının tamamı kabul ediliyor, `id`/`fw`/sebep
   uzunlukları ve `unknown`/`never` durumları test edildi; koordinat ve query'de kimlik reddi korunuyor. Kalan tek
   bilinmeyen, **gerçek cihazın** bu query'yi *canlı* göndermesi (modem/USERDATA kanıtı), ki o da firmware değil
   donanım/şebeke kanıtıdır.

## 7) Kanıt sınırları
- Bu servis **hiç çalıştırılmadı** (yalnız in-process host testleri).
- Şema uyumluluğu **kaynak-kod düzeyinde** kanıtlanmıştır (`health_report.cpp`/`.h` okunarak, altın query'ler serializer'ın
  sırasına bağlanarak); **firmware derlenmedi/çalıştırılmadı**, cihazdan canlı query alınmadı.
- SSH doğrulaması **salt okunur**dur (`id`, `hostname`, `uname -r`, `sudo -n true`); sunucuda hiçbir dosya/servis değişmedi.
- `last_contact` = sunucu alım zamanı; **cihazın gerçekten gönderdiği** ancak modem kanıtı sonrası doğrulanır.
- `device_last_position_utc` **cihaz bildirimidir**; sunucu doğrulaması değildir ve Traccar kaydıyla eşleştirilmeden "konum alındı" sayılmaz.
