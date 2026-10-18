# Positionless health receiver — yerel paket (kurulmadı, dışa açık kabul yolu YOK)

Cihazın **konumsuz** sağlık raporunu kabul edecek en küçük yerel servis + testleri.
Bu görevde **sunucuya kurulmadı, Caddy'ye eklenmedi, cihaz/port/upload yapılmadı.**

## 1) Neden bu tasarım
| Gereksinim | Nasıl karşılanıyor |
|---|---|
| **Konumsuz kabul** | `lat/lon/latitude/longitude/alt/speed/...` anahtarları **400 `position-not-allowed`**; kayıt gövdesinde koordinat alanı hiç yok |
| **Gerçek auth kesinleşmeden açık kabul yolu yok** | `--auth-mode closed` **varsayılan**: her istek **403 `auth-not-configured`**, hiçbir şey yazılmaz. Caddy snippet'i de `/health` için `respond 403` placeholder'ı taşır |
| **Token URL/kod/günlükte yok** | Kimlik **yalnız header** (`X-Moto-Auth`); query'de `token/auth/key/...` görülürse **400 `auth-in-query`**; günlük/state içinde token **hiç yazılmaz**; kimlik dosyası **SHA-256 özet** tutar (düz metin yok) |
| **Sunucu alım zamanı ≠ cihaz zamanı** | `server_received_utc/epoch` = **sunucu saati** (tek yetkili "son haberleşme"); `device_utc` = cihazın iddiası, **`device_reported`** etiketli; `device_last_position_utc` = cihazın **kendi son başarılı gönderimi**, ayrı alan ve **`device_reported`** / `absent` etiketiyle. `utc`'den türetilmez, Traccar/DB'den okunmaz |
| **Doğrulama + boyut sınırı** | whitelist anahtar seti (cihaz serializer'ı + `lp`/`lp_http`), `v=1`, `id` formatı, değer ≤64 B ve karakter seti, query ≤2048 B (**414**), değer aşımı **413**, header 32/4096 B, path **tam** `/health` |
| **Sınırlı saklama** | cihaz başına JSONL **0600**, `--max-lines 2000` → aşınca son **1000** satır; ayrıca atomik `state-<id>.json` |
| **Redirect yok** | yalnız 200/400/403/404/405/413/414; 3xx testte FAIL |
| **Loopback only** | `127.0.0.1` bind + peer kontrolü |
| **Eşzamanlılık** | kayıt başına **tek kilit**: `append + trim + state` tek kritik bölüm → eşzamanlı yazmada kayıp yok, satır sayısı cap'i aşamaz |
| **Yavaş/eksik istek** | `--read-timeout` (varsayılan 5 s) + `--max-workers` (varsayılan 8); doygunlukta **503**, worker serbest kalır |
| **POST/gövde** | yalnız `GET`; `POST/PUT/DELETE` → **405** ve **hiçbir kayıt yazılmaz** (eksik gövde asla başarı sayılmaz) |

## 2) Dosyalar
- [`health_service.py`](health_service.py) — servis (stdlib, bağımlılıksız)
- [`caddy/health.snippet`](caddy/health.snippet) — **fail-closed** `handle /health { respond 403 }`; gerçek proxy satırı **yorumlu**, auth kesinleşince açılacak
- [`systemd/moto-health.service`](systemd/moto-health.service) — şablon (`--auth-mode closed`), kurulmadı
- [`tests/test_health_service.py`](tests/test_health_service.py) — 21 host testi

## 3) Yerel doğrulama
```bash
python -m unittest discover -s deploy/health-service/tests -v     # 21 test
```
Kapsam (24 test): closed modun **her şeyi** reddetmesi; geçerli raporun kabulü; **iki saatin ayrı** tutulması; `lp` yoksa `absent` etiketi; yanlış/eksik kimlik; **kimliğin cihaz id'sine bağlı** olması; query'de auth anahtarı; konum anahtarları; bilinmeyen/çift anahtar; şema/id eksikliği; 414/413; tam yol (`/healthz`, `/health/x` → 404); GET dışı → 405; retention; token'ın log/state'e **hiç** yazılmadığı; kimlik dosyasının yalnız özet tuttuğu; **36 eşzamanlı raporda kayıp yok**; **burst sonrası cap aşımı yok + state yarım yazılmıyor**; **takılı POST 405 ile hızlı reddediliyor ve normal GET bloklanmıyor**.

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
Caddy: `caddy/health.snippet` bloğunu **catch-all'dan önce** ekle; `caddy validate` **kopya** üzerinde; `/ingest*` ve catch-all satırları **birebir** kalmalı.

**Sunucu hakkında kullanıcı tarafından doğrulanan (Oracle ekranı, bu makineden teyit edilmedi):**
instance adı **traccar-server**, SSH kullanıcısı **ubuntu**, **1 GB RAM**. Bu yüzden iki servis de
stdlib/tek süreç ve düşük bellekli tutuldu (`--max-workers` varsayılanı 8, JSONL saklama sınırlı).
Sunucu erişimi bu makinede **yok**; kurulum/reload yapılmadı.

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
1. **Gerçek kimlik doğrulama** — modem/USERDATA kanıtı gelmeden seçilmiyor; bu yüzden Caddy tarafı 403 placeholder'da.
2. **Sunucu doğrulaması** (boş port, canlı Caddy, kaynaklar) — yapılandırılmış SSH erişimi (kullanıcı adı + özel anahtar/agent + sudo) bu makinede **yok**.
3. **Cihaz tarafı**: `HEALTH_*` sabitleri doldurulmadı ve **Blocked** kapısı korunuyor
   ([`health_send.cpp`](../../src/health_send.cpp): `transport == nullptr` → Blocked; endpoint/boolean bunu açmaz).

## 7) Kanıt sınırları
- Bu servis **hiç çalıştırılmadı** (yalnız in-process host testleri).
- `last_contact` = sunucu alım zamanı; **cihazın gerçekten gönderdiği** ancak modem kanıtı sonrası doğrulanır.
- `device_last_position_utc` **cihaz bildirimidir**; sunucu doğrulaması değildir ve Traccar kaydıyla eşleştirilmeden "konum alındı" sayılmaz.
