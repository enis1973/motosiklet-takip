# SYNTHETIC USERDATA probe — yerel paket (kurulmadı, uygulanmadı)

`X-Moto-Probe` **sentetik** başlığının A76XX + Caddy zincirinde nasıl davrandığını
ölçmek için gereken en küçük sunucu parçası. Bu klasördeki hiçbir şey bu görevde
sunucuya kurulmadı, reload edilmedi, cihaza dokunulmadı.

## 1) Firmware sözleşmesi (yalnız ilgili fonksiyonlardan)
[`src/userdata_probe.cpp`](../../src/userdata_probe.cpp) — `requestUrl()`, `exchange()`,
`setSyntheticHeader()`, `run()`:

| Adım | URL | Başlık |
|---|---|---|
| **R0** baseline | `<base>?run=<id>&step=0` | **yok** |
| **R1** apply A | `…&step=1` | `X-Moto-Probe: A-<id>` |
| **R2** overwrite B (aynı HTTPINIT oturumunda) | `…&step=2` | `A-<id>` **ve** `B-<id>` (stale + yeni) |
| **R3** HTTPTERM/HTTPINIT sonrası | `…&step=3` | **yok** |

## 2) Servis sözleşmesi
| Kural | Davranış |
|---|---|
| Yol | **tam** `/probe` (wildcard/alt yol yok; `/probe/x` → 404; redirect yok) |
| Query | **yalnız** `run=<1..9…>&step=<0\|1\|2\|3>`; başka anahtar/eksik/yanlış değer → **400** (ban gevşetilmedi) |
| Başlık **yok** | **geçerli gözlem**, kaydedilir: `probe_present=false, probe_count=0, probe_values=[]` |
| Tek/çift başlık | `headers.get_all` ile **tümü sırayla**: `probe_count` 1/2/…, `probe_values` listesi (R2 burada ayırt edilir) |
| Biçim | değer `^(A|B)-<run>$` olmalı; **tek** geçersiz değer tüm isteği 400 yapar ve **hiç kayıt üretilmez** |
| Diğer başlıklar | **asla** kaydedilmez; gövde içeriği de saklanmaz (yalnız `body_bytes`) |
| Yöntemler | `GET`/`POST`; diğerleri 405 (base-class 501 değil) |
| Gövde | ≤1024 B; aşarsa **413**; **eksik gövde → 408 ve kayıt yok** |
| Saklama | JSONL **0600**, `--max-lines 400` → aşınca son **200** satır |

## 3) Kaynak korumaları (bu sürümde eklendi)
- **Okuma zaman aşımı** (`--read-timeout`, varsayılan 5 s): yavaş/eksik istemci worker'ı süresiz tutamaz.
- **Sınırlı eşzamanlılık** (`--max-workers`, varsayılan 8): dolduğunda bağlantı **anında 503** alır (thread yığılması yok).
- **Kilit**: her kaydın **append + trim** işlemleri tek kritik bölümde (eşzamanlı yazmada kayıp ya da cap aşımı yok).

## 4) Dosyalar
- [`probe_server.py`](probe_server.py) — servis (stdlib)
- [`caddy/probe.snippet`](caddy/probe.snippet) — tam `handle /probe`, catch-all'dan **önce**
- [`systemd/moto-probe.service`](systemd/moto-probe.service) — şablon (kurulmadı)
- [`verify/selftest_loopback.py`](verify/selftest_loopback.py) — donanımsız yerel doğrulama
- [`verify/curl-matrix.sh`](verify/curl-matrix.sh) — sunucuda kurulumdan **sonra**

## 5) Yerel doğrulama
```bash
python deploy/userdata-probe/verify/selftest_loopback.py      # SELFTEST_RESULT=PASS
```
Kapsam: 8 bölüm — sözleşme (başlıksız gözlem), tek/çift başlık sırası, geçersiz değerde
kayıt yok, query banı (10 negatif vaka), verb/gövde sınırları, **48 eşzamanlı istekte
kayıpsız yazma**, **burst sonrası cap aşımı yok**, **takılı POST kaydedilmiyor ve
worker'ı serbest bırakıyor**.

> Host kanıtıdır: modem, TLS, Caddy veya sunucu davranışı **kanıtlanmadı**.

## 6) Kurulum / kaldırma (SONRA, elle)
Kurulum, `probe_server.py` + unit + Caddy bloğu; kaldırma, bloğu silip `diff -u` ile
yalnız o bloğun değiştiğini kanıtlamak (`README` §5 eski sürümdeki adımlarla aynı).
`/ingest*` → 5055 ve Traccar **hiç değişmez**.

## 7) Kanıt sınırları
- Paket **çalıştırılmadı** (yalnız in-process host testleri).
- Bu probe **yalnız** “sentetik başlık korunuyor/temizleniyor mu” sorusunu üretir;
  gerçek kimlik doğrulama iddiası **yoktur** ve token hiçbir biçimde bu pakette yoktur.
