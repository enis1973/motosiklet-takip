# Session Status (WIP)

Bu dosya, çalışmanın geçici durum kaydıdır. Amaç, mevcut teşhis iyileştirmelerinin
son incelemeye kadar korunması ve doğrulanmamış noktaların açıkça işaretlenmesidir.

## SAHA DURUMU (2026-10-14) — yükleme, kullanıcı gözlemi ve AÇIK maddeler

> Kanıt türleri ayrı tutulur: **YÜKLENDİ** (cihaz), **KULLANICI GÖZLEMİ** (sunucu),
> **ÖLÇÜM** (cihaz/seri), **DOĞRULANMADI**. Bu belgeye gerçek koordinat, KML veya
> ham seri kaydı YAZILMAZ.

- **YÜKLENDİ:** süreklilik paketi cihaza yüklendi (2026-10-14 13:49, `-track`,
  `--upload-port COM3`); dört flash bölgesinin dördünde `Hash of data verified.`
  (bootloader 15104 B, partition 3072 B, boot_app0 8192 B, uygulama 400608 B).
  Yükleme sonrası 300 s izleme sonucu: aşağıdaki G bölümü.
- **KULLANICI GÖZLEMİ (sunucu): 15:00'ten itibaren PİLDE yeni Traccar kayıtları
  görüldü.** Yani cihaz batarya ile (USB/laptop olmadan) çalışırken de sunucuya
  kayıt göndermiş görünüyor. Bu bir SUNUCU gözlemidir; kayıtların içeriği,
  zaman aralıkları ve konum doğruluğu bu oturumda İNCELENMEDİ.
- **ÖLÇÜM (sabit cihaz): yaklaşık 47 m'lik bir SIÇRAMA bulundu.** Bu sıçramanın
  hareket kararına (anchor/hareket filtresi/relokasyon) nasıl yansıdığı ve o
  pencerede bir **reset/reboot** olup olmadığı **henüz BİLİNMİYOR**: kalıcı kayıt
  (NVS) ile sunucu tarafı aynı pencerede okunmadan söylenemez.
- **DOĞRULANMADI:** (1) gerçek sürüş (hareket kadansı + dönüş noktaları),
  (2) şebeke kurtarma yolu (SIM/kayıt/attached/PDP) ve (3) sensör donanım testi
  (ADXL345/HW-614). Bu üçü henüz sahada/laboratuvarda çalıştırılmadı; hiçbiri
  "doğrulandı" sayılmaz.
- Gizlilik: koordinat, KML, ham GNSS yanıtı veya sır bu belgeye eklenmez.

## TAKİP SÜREKLİLİĞİ DÜZELTME PAKETİ (2026-10-14, dal/HEAD `c66fd98`, YENİ COMMIT YOK)

> **Durum: YALNIZ KOD + HOST TESTLERİ + DERLEME.** Upload, seri izleme tekrarı,
> sunucu değişikliği, commit/push/merge YAPILMADI; cihazdaki imaj DEĞİŞTİRİLMEDİ.

### A) Bugünkü ölçüm (tek 300 s pencere, 13:21:25-13:26:25 +03, COM3, TX yok)
`AT+CGPSINFO wait: elapsed=64s polls=10 nofix=10 ... samples=0/1 lastPollMs=306 last=no-fix`
→ `elapsed=319s polls=58 nofix=58`; **malformed/missing/timeout/error/overflow/busy/
invalidUtc/resyncs = 0**, **0 HTTP**, **0 kuyruk hareketi**, **0 panic/reset**.
Cihaz kimliği: `VID:PID=1A86:55D3 SER=5B90154829` (bugün **COM3**; dün COM5 idi ->
port adı oturumlar arası değişiyor). Yükleme yapılmadığı için **çalışan imaj revizyonu
kanıtlanmadı** (pencerede boot başlığı yok).

### B) Kanıtlanan kusurlar (koddan, 300 s ölçümüyle tutarlı)
1. **Fix yokluğu kuyruğu bloke ediyordu.** `step()` içinde tek bir GNSS edinimi
   (<= 600 s) bitmeden gönderim bloğuna gelinebiliyordu; fix gelmezse
   `return Step::FixUnavailable` ile **gönderim tamamen atlanıyordu**. Park örnekleme
   hedefi 2 s olduğu için bu sürekli tekrarlıyordu -> saatler boyunca hiçbir kayıt
   sunucuya gitmez (dünkü 4 saatlik boşlukla aynı aşama).
2. **Kuyruk yaşı sınırsızdı** (sınırsız eski kayıt gönderimine açık).
3. **Desync kalıcı sessiz duruştu** (gözetimsiz takip için tek hata = kalıcı durma).
4. **Kalıcı kayıt yoktu** -> uzun kesintinin nedeni sonradan kanıtlanamıyordu.
5. Şebeke katmanları (SIM / kayıt / attached / PDP) **ayrıştırılmıyordu**; kurtarma yolu yoktu.

### C) Yapılan düzeltmeler (dosya:satır)
- **GNSS dilimleme** ([`src/tracker.cpp`](src/tracker.cpp:189), [`src/tracker.h`](src/tracker.h:160)):
  edinim artık `gnssSliceMs` (20 s) uzunluğunda **kısa dilimler**; dilim biter, scheduler
  gönderim kapısını yeniden değerlendirir; toplam arama hâlâ `gnssMaxWaitMs` (<= 600 s)
  ile sınırlı ve dilimler arası `gnssSlicePauseMs` (5 s). GNSS motoru AÇIK kalır.
- **Fix yokluğu gönderimi engellemiyor**: fix yoksa ve gönderim vadesi gelmiş + kuyruk
  doluysa (TLS bağlamı + güvenilir UTC hazırsa) gönderim bloğuna **düşülür**; kayıt
  **kendi GNSS zamanıyla** gönderilir, yeni ölçüm gibi üretilmez
  ([`src/tracker.cpp`](src/tracker.cpp:372)).
- **Kuyruk yaşı** ([`src/track_policy.cpp`](src/track_policy.cpp:193) `queueDropAged`,
  `maxQueuedAgeSec` = 6 h): süresi geçen kayıt **reddedilir**, sayılır ve zaman aralığı
  saklanır; ölçüm zamanı olmayan kayıt yaşlandırılmaz (kanıt yoksa silinmez).
- **Şebeke kurtarma** ([`src/net_recovery.cpp`](src/net_recovery.cpp:60)): `AT+CPIN?` ->
  `AT+CREG?`/`AT+CEREG?` -> `AT+CGATT?` (+sınırlı `AT+CGATT=1`) -> `AT+CGDCONT?` ->
  `AT+CGACT?` (+sınırlı `AT+CGACT=1,<cid>`); ölçülemeyen durum UNKNOWN kalır,
  **APN asla yazılmaz** (boş `TRACK_APN`), **modem resetlenmez**, tur süresi sınırlı
  (`TRACK_NET_ROUND_TIMEOUT_MS` 30 s), deneme sayıları sabit.
- **Desync kurtarma** ([`src/tracker.cpp`](src/tracker.cpp:1085)): latched kanalda
  **körlemesine komut yok**; sınırlı drain + doğrulanmış `AT` handshake (`tryResync`);
  başarıda `handshakeOk/gnssReadyCached/contextVerified/netReady/rootChecked`
  **geçersiz kılınır** ve yeniden doğrulanır; turlar tükenirse **engel açıkça raporlanır**
  ve durulur. GPIO/power-cycle **yok** (kart revizyonu/güç kontrolü doğrulanmadı).
- **Teşhis** ([`src/run_state.cpp`](src/run_state.cpp:1), [`src/main.cpp`](src/main.cpp:726)):
  firmware damgası (`__DATE__ __TIME__`), **reset nedeni** (`esp_reset_reason()` + metin),
  son başarılı GNSS UTC / son kabul edilen gönderi UTC+HTTP durumu, **hata sınıfı**
  (GNSS/NETWORK/HTTP/AT_DESYNC/STORAGE) - hepsi koordinatsız. Kalıcı kayıt (NVS)
  **yalnız önemli geçişlerde** ve en çok dakikada bir (`shouldWrite`), poll/aşama başına değil.
- **Pil ölçümü EKLENMEDİ**: kart şeması/ölçüm devresi doğrulanmadığı için voltajdan
  tahmini yüzde üretilmez.

### D) Doğrulama (bu oturumda)
- **Native testler: 342/342 PASSED** (`pio test -e native`; dilimleme, fix-yokken gönderim,
  bayat kayıt reddi, şebeke ayrıştırma+kurtarma, APN yazmama, desync kurtarma + önbellek
  geçersizleştirme, kurtarma turlarının tükenmesi, HTTP hatasında kaydın korunması,
  NVS kayıt round-trip + yazma sınırı, **hareket kadansı ve dönüş noktalarının korunması**).
- **Dört firmware derlemesi SUCCESS** (`-4g`, `-httpstest`, `-tracktest`, `-track`).
  `-track`: RAM **%7.3** (24056 B, değişmedi), Flash **%12.0** (400253 B; +25 KB).
- **`git diff --check` temiz**; dal/HEAD değişmedi (`c66fd98`).

### E) KALAN DONANIM/SUNUCU BELİRSİZLİKLERİ (kanıtlanmadı)
- **GNSS fix yokluğunun nedeni**: iç mekân/park koşulu mu, **anten/besleme arızası** mı?
  Açık havada ölçüm olmadan ayrılamaz; bu oturumda kalıcı log yoktu, tek pencere var.
- **Dünkü 17:00-23:59 penceresi**: cihaz tarafı kanıt üretilemez (kalıcı kayıt yoktu);
  **sunucu tarafı da bu makineden okunamadı** (SSH anahtarı/agent yok; `ab_login_*.ps1`
  sırları saklamıyor). Yalnız dış HTTPS: zincir geçerli (RSA-2048, ISRG Root X1) ve web
  kökü HTTP 200 - **bu ingest/DB kanıtı DEĞİLDİR**.
- **Çalışan imajın revizyonu** ve **kart revizyonu/güç kontrolü** doğrulanmadı.
- Pil sağlığı/akım tüketimi ölçülmedi (fix-yok döngüsünün motoru açık tutması bir
  hipotezdir, ölçüm değil).

### F) TEK KONTROLLÜ SAHA TESTİ PLANI (sonraki adım)
1. Tek yükleme (`-track`) + **açık havada** 20-30 dk **hareket** testi.
2. Beklenen kanıt: `quality sample n/1 accepted` (ilk fix), ardından **5 s** hareket
   kadansıyla `send result: HTTP 200 ...`; fix kaybı olsa bile **kuyruk kayıtlarının
   gönderilmeye devam etmesi** (düzeltmenin asıl kabul ölçütü).
3. Sunucu tarafında karşılık gelen kayıtlar (varsa yetkili oturumla) - 200 ile DB/map
   kaydı AYRI kanıttır.
4. Başarısızlıkta tek pencere: salt-okunur oturum kontrolü + cihazın kalıcı kaydı
   (`boot`, `rst`, `gnss`, `http`, `err`) okunarak neden sınıflandırılır.

### G) Yükleme + tek 300 s izleme sonucu (2026-10-14 13:49-13:54, COM3)
- **Yükleme öncesi iki yol kontrol edildi.** (1) Yaş saatı: `refEpoch/refMs` YALNIZ
  geçerli bir fix'te birlikte tazelenir ve yaş `projectEpoch(refEpoch, refMs, now())`
  ile **monoton zamanla ilerler** -> 6 saatlik sınır donmaz; kayıtların ölçüm zamanı
  değişmez (`po.nowEpochUtc = 0`). **Kusur yok.**
  (2) Desync kurtarması `contextVerified`'ı geçersiz kıldıktan sonra fix-yok dalındaki
  geri düşme koşulu da `contextVerified` istiyordu -> **KUSUR**: kurtarma sonrası fix
  gelmezse kuyruk gönderilemiyor ve TLS hiç yeniden doğrulanamıyordu (yeni fix kilidi).
  **Düzeltme**: koşul yalnız "gönderim vadeli + kuyruk dolu" ([`src/tracker.cpp`](src/tracker.cpp:416));
  önkoşullar (güvenilir UTC -> TLS -> 200) gönderim bölümünde zorlanır ve RAPORLANIR
  (güvenilir saat yoksa gönderim yine engellenir ve engel adıyla bildirilir).
- **Regresyon testleri (3 yeni)**: yaş saatı fix'siz ilerler + kayıt kendi zamanıyla
  gider; desync sonrası TLS güvenilir referansla yeniden doğrulanır ve kuyruk gider;
  güvenilir UTC yokken gönderim engellenir ve engel raporlanır. **Toplam 345/345 PASSED**;
  **dört derleme SUCCESS**; `git diff --check` temiz.
- **Tek yükleme** (`-track`, `--upload-port COM3`): **dört flash bölgesinin dördünde
  `Hash of data verified.`** (0x0 bootloader 15104 B, 0x8000 partition 3072 B,
  0xe000 boot_app0 8192 B, 0x10000 uygulama 400608 B); chip ESP32-S3 rev v0.2.
- **Boot/reset (NVS)**: `boot=1;rst=1;gnss=0;http=0;status=4294967295;err=NONE;fw=Oct 14 2026 13:40:20;`
  -> **kalıcı kayıt bu boot ile İLK kez oluştu**: NVS'te önceki oturuma ait kayıt YOK
  (özellik o zaman yoktu) -> "eski boot kaydı" yok; gösterilen değerler MEVCUT oturumun
  boot geçişidir. Reset nedeni `1 = power-on / battery connect` (panic/watchdog DEĞİL).
- **Firmware damgası**: `Oct 14 2026 13:40:20` (yüklenen imajın derleme damgası).
- **GNSS/anchor**: pencerede **fix yok**; `quality sample`/anchor satırı **hiç yok** ->
  anchor 0/5, kayıt üretilmedi. İç mekân/park koşuluyla tutarlı; **anten/besleme arızası
  bu pencereyle DIŞLANAMAZ**.
- **Şebeke kurtarma**: devreye **girmedi** (gönderim vadesi hiç gelmedi: kuyruk boş +
  anchor yok) -> bu pencerede test EDİLMEDİ.
- **HTTP / kuyruk**: hiç HTTP denemesi yok, kuyruk hareketi yok (gönderilecek kayıt yok).
- **Panic/desync**: **0 panic, 0 reset, 0 desync**; döngü 300 s canlı kaldı ve
  `acquire -> (gnsstime link check) -> poll AT+CGPSINFO` kadansı ~20 s'de bir tekrarladı
  (20 s dilim + 5 s ara) -> süreklilik düzeltmesi sahada da çalışıyor (kalıcı duruş yok).
- **BİLİNEN TEŞHİS BOŞLUĞU (yalnız görünürlük, davranış değil)**: dilimleme sonrası
  `gp.statusIntervalMs = sliceMs` olduğundan `AT+CGPSINFO wait: still waiting` satırı
  **hiç yazılmadı** (durum kontrolü dilim bitişine denk geliyor). En küçük düzeltme:
  `statusIntervalMs = max(5000, sliceMs / 2)`. Kullanıcı talimatı gereği **tekrar
  yükleme yapılmadı**; saha testi yüklemesiyle birlikte alınacak.
- **Park penceresinden sürüş başarısı ÇIKARILMADI**: bu pencere yalnız "fix yok ->
  gönderim yok" durumunu ve lopin canlı kaldığını gösterir.

## SAHA OLAYI + YIĞIN DÜZELTMESİ (2026-10-13) — yükleme sonrası reboot döngüsünün kanıtlı nedeni

> **Gerçek donanım oturumu.** Cihaz: `VID_1A86&PID_55D3\5B90154829` → **COM5** (cihaz
> listesinden doğrulandı, ad varsayılmadı). Yükleme **tek** kez yapıldı; ek reset/boot
> döngüsü yok. Commit/push/merge/reset/clean ve sunucu değişikliği YAPILMADI.

### 1) Gerçek reset nedeni (kanıt: cihaz seri çıktısı, filtre uygulanmadı)
```
Guru Meditation Error: Core  1 panic'ed (Unhandled debug exception).
Debug exception reason: Stack canary watchpoint triggered (loopTask)
Backtrace: 0x4037cf44 ... 0x4200fa47 0x420113ed 0x42007051 0x42007f7b 0x42012f82
```
ELF (yüklenen `-track` imajı) üzerinden `addr2line` ile çözülen zincir:
`loopTask → setup() → runTrackLoop() → tracker::run() → tracker::step() →
AtClient::send() → sendOnce() → ArduinoUartStream::write() → UART yazımı (ESP-IDF)`
→ **loopTask yığını ilk AT yazımında taşıyordu** (`Stack canary watchpoint triggered (loopTask)`).
Ölçülen döngü: **~2,8 s'de bir yeniden başlama** (60 s'de 21 panic, 600 s'de ≈216 reboot).

### 2) Kök neden ve DÜZELTME (yığını büyütmeden)
- Kök neden: `runTrackLoop()` içinde **yığın üzerinde** duran büyük durum nesneleri:
  `tracker::Status` = **4752 B** ve `tracker::Config` = **424 B** → **5176 B**
  (8 KB loopTask yığınının ~%63'ü), derin çağrı zinciri (step → AT → UART) için
  yalnızca ~3 KB kalıyordu.
- Düzeltme ([`src/main.cpp`](src/main.cpp:1061)): bu iki nesne **statik ömre** taşındı
  (`static … cfgStorage / stStorage` + referanslar); **yığın boyutu BÜYÜTÜLMEDİ**
  (beklenen yaşam süresi tüm çalışma olduğu için statik depolama doğru seçimdir).
- Yeni **ölçülen** teşhis: durum bloğunda `loopTask stack free (min)`
  (`uxTaskGetStackHighWaterMark`) → yığın payı artık SAYI olarak görünür
  (sessiz reboot döngüsü yerine ölçüm).
- Doğrulama: `-track` **RAM %5.7 → %7.3** (+5220 B .bss) = yığından alınan boyutun
  doğrudan kanıtı; `.bss` sembolleri: `stStorage 0x1290`, `cfgStorage 0x1a8`.

### 3) Doğrulama sonuçları
- **331/331 native test PASSED**; **dört ortam SUCCESS** (`-4g` %10.5, `-httpstest`
  %9.6, `-tracktest` %10.3, `-track` %7.3 RAM / %11.2 Flash 375009 B);
  `git diff --check` **temiz**.
- **Tek yükleme SUCCESS** ve **dört flash bölgesinin dördünde `Hash of data verified.`**
  (0x0 bootloader 15104 B, 0x8000 partition 3072 B, 0xe000 boot_app0 8192 B,
  0x10000 uygulama 375376 B).
- **Tek 300 s izleme (DTR/RTS kapalı, TX yok): 0 panic, 0 stack-canary, 1 boot**
  → **reboot döngüsü bitti** (düzeltme öncesi ~2,8 s/boot). Kanal desync/kalıcı duruş yok.

### 4) Cihazın KALAN gerçek durumu (bu oturumda çözülmedi: ortam koşulu)
- Cihaz **park hâlinde ve iç mekânda**; GNSS **fix yok**:
  `AT+CGPSINFO wait: elapsed=287s polls=52 nofix=52 timeout=0 error=0 resyncs=0 samples=0/1 last=no-fix`
  → **anchor 0/5** (1/5'e bile girilmedi), kayıt yok, **HTTP denemesi yok** (0 `send result`, 0 `HTTP 200`).
- Yani "Traccar'da 2 saattir yeni konum yok" zinciri **fix yok → gönderim yok** olarak
  görünür durumdadır; **HTTP/kuyruk/Traccar bu pencerede hiç devreye girmedi**. Ölçülen
  GNSS **yoklama kadansı** ≈ 5,5 s (`polls=52` / 287 s, `lastPollMs≈306`).
- **Dürüst sınır:** 2 saatlik sürenin tamamı log ile kanıtlı değildir (kalıcı log yok);
  kanıt, iki ayrı pencerede aynı **fix-yok** aşamasının görülmesidir.
- Bu nedenle **rota paketi (5 s çözünürlük, dönüş korunması, kuyruk/backlog) sahada
  DOĞRULANMIŞ SAYILMAZ**; açık havada gerçek sürüş gerekir.

### 5) Alan notları / araç
- Cihazdan **hiçbir koordinat, URL, IMEI, ham AT yanıtı veya sır** yazdırılmadı; koordinat
  benzeri satırlar filtrelendi, ancak **panic/reset/backtrace satırları filtre DIŞI** bırakıldı
  (kanıt).
- Bu oturumda kullanılan izleme aracı (`_tmp_serial_window.py`) **dökümü yazdırmadan ÖNCE
  diske yazar** ve konsol kodlama hatasına toleranslıdır (önceki oturumda bu hata bir
  pencereyi kaybettirmişti); proje/firmware kodu değildir.

### 6) Kapanış kaydı ve KANIT SINIRLARI
- **Kullanıcı bildirimi (bu oturumun sonrasında):** Traccar'da **yeni zaman damgalı
  kayıtlar** ve **koordinat değişimi** görüldü → yığın düzeltmesinden sonra cihaz,
  fix aldığında **gönderim yapıyor** ve harita ilerliyor.
- **Doğrulanmış kanıtlar:** rota geliştirmesi + **331/331 native test**; **dört başarılı
  derleme**; loopTask **stack-canary** hatasının yakalanması ve büyük durum nesnelerinin
  (`Status` 4752 B + `Config` 424 B) **statik ömre** taşınması; **tek yükleme** + dört
  flash bölgesi **hash doğrulaması**; ardından **300 s'de yeniden başlama görülmemesi**
  (0 panic / 0 stack-canary / 1 boot); `git diff --check` temiz.
- **DOĞRULANMADI (açıkça belirtilir):**
  - **mutlak konum doğruluğu** (haritadaki noktanın gerçek konuma sapması) ölçülmedi;
  - **sürüşte güzergâh başarısı**: 5 s rota çözünürlüğü, dönüş noktalarının korunması ve
    backlog eritme sahada denenmedi (bu oturumun pencereleri park hâlinde ve fix-yok
    aşamasındaydı);
  - gerçek 2 s / 5 s örnekleme kadansı ve `maxSampleGapMs` değerleri donanımda ölçülmedi;
  - **HTTP 200 ile sunucu DB/harita kaydı ayrı kanıttır**; bu oturumda hiç HTTP denemesi
    olmadı, kullanıcının gözlemi sonraki bir gönderime aittir;
  - hostname doğrulaması için **negatif test** hâlâ yok.

## Rota çözünürlüğü paketi (2026-10-13, aynı dal/HEAD 96457ff) — kadans ayrımı, aynı-yanıt metriği, rota ölçümü

> **Durum: YALNIZ HOST TESTLERİ + DERLEME.** Cihaza yükleme, seri monitör, commit/push
> veya sunucu değişikliği YAPILMADI. Gerçek modem/şebeke davranışı doğrulanmadı.

### 1) Park ve hareket kadansı AYRILDI; 60 s alt sınırı hareket için kaldırıldı
- `Cadence`: **park `sendIntervalSec = 60`**, **hareket `movingSendIntervalSec = 5`**
  (ROTA HEDEFİ), **backlog `backlogSendIntervalSec = 1`**
  ([`src/track_policy.h`](src/track_policy.h:37), [`src/config.h`](src/config.h:251)).
- Kapı etkin aralığı: **backlog varsa 1 s**; yoksa **hareket (veya MOVE-CANDIDATE
  beklerken) 5 s**; parkta 60 s ([`src/tracker.cpp`](src/tracker.cpp:160)).
  **Başarılı gönderimden sonra backlog varsa 60 s BEKLENMEZ.**
- **Örnekleme önceliği korunur:** vadesi gelmiş örnek her zaman gönderimden ÖNCE
  alınır; UART'ta tek işlem vardır.

### 2) Kayıt seçimi: süre / mesafe / güvenilir dönüş; bütçe 5 s hedefini ENGELLEMEZ
- Seçim koşulları: ilk nokta, **gerçek dönüş**, **hareket sırasında ≥ 50 m adım** veya
  **mod aralığı** (hareket 5 s, park 60 s) ([`src/tracker.cpp`](src/tracker.cpp:566)).
- Üretim bütçesi (**token bucket**) aralığı **mod aralığına** eşittir ve yalnızca
  **ÖLÇÜLEN en uzun gönderim süresi** ondan büyükse yükseltilir
  ([`src/tracker.cpp`](src/tracker.cpp:536)) → hızlı ağda 5 s hedefi bütçe tarafından
  **kısıtlanmaz**.
- **Kapasite yetmezse hedefin sağlanamadığı AÇIKÇA raporlanır:** `routeTargetMisses`
  sayacı + `routeTargetMet` kararı + hedefin kendisi (`movingSendIntervalSec`, asla
  sessizce 60 s'ye düşürülmez) — [`src/main.cpp`](src/main.cpp:1005).

### 3) Sayaçlar: "deferred" yerine ELENEN/KAYBEDİLEN kayıt
- `recordsEliminated` (**elenen/kaybedilen**, artık "deferred" değil),
  `turnPointsEliminated` (**dönüş noktası elenmesi ayrıca görünür**),
  `candidatesDiscarded` (hareket politikasının attığı tutulmuş adaylar:
  [`MovementResult::discardedCount`](src/track_policy.h:325)),
  `recordsDecimated` (yeni bilgi yok).
- **Aynı GNSS zamanı YALNIZCA BİR KEZ saklanır** (`lastRecordEpoch`): teyit anında
  geri verilen aday, park anchor'ı olarak zaten saklanmış olabilir → **yinelenen
  nokta üretilmez** (FIFO monotonluğu korunur; [`src/tracker.cpp`](src/tracker.cpp:620)).

### 4) Konum, zaman, kalite, SPEED ve COURSE aynı CGNSSINFO yanıtından
- [`parseCgnssInfo`](src/parsers.cpp:1109) artık `<alt>`, `<speed>`, `<course>`
  alanlarını **aynı yanıttan** ayrıştırır; boş/eksik alan **geçersiz kalır**.
- Fix'e aktarım **yalnız bu ölçümden** yapılır ([`src/gnss_time.cpp`](src/gnss_time.cpp:764));
  **eksik hız başka komuttan DOLDURULMAZ**.
- **Hız birimi:** `<speed>` alanı, +CGPSINFO `<speed>` ile AYNI belgelenmiş birimdedir
  (**KNOTS**: A76XX GNSS Application Note V1.03 §5.2; A76XX AT Command Manual V1.09
  §24.2.11) ve aynı sınırlı `knots→km/h` dönüşümü kullanılır; testte **20 kn = 37.0
  km/h** ölçüldü.
- **Eksik hız** durumunda hareket kanıtı **geçerli zamanlı koordinatlardan türetilen
  hız** ile sağlanır ([`MovementFix::derivedSpeedKmh`](src/track_policy.h:188),
  [`src/track_policy.cpp`](src/track_policy.cpp:370)).

### 5) ÖLÇÜLEN rota çözünürlüğü (15 dk, 5 s kadans, hızlı HTTP 200)
- **Kayıt aralığı (steady): 5.26 s**; en uzun aralık **10.5 s** (yalnız rota başı
  ısınması) → **hedef TUTTU: `routeTargetMisses = 0`, `routeTargetMet = true`**.
- 180 örnek → **178 kayıt seçildi, 178 gönderildi**, `eliminated = 0`,
  `dropped = 0`, kuyruk **≤ 1–3**; gönderimler **artan zaman damgalı (FIFO)**.
- **Çok dönüşlü rota (17 dönüş):** `turnRecords = 17`, **`turnPointsEliminated = 0`**,
  her dönüşün ölçüm zamanı gönderilen akışta **mevcut** (rota deliksiz), kayıt aralığı
  yine **5.26 s**.
- **Yavaş HTTP (7 s yanıt):** gönderim süresi ÖLÇÜLDÜ ≥ 6 s → **üretim aralığı 7 s'ye
  uyarlandı**, `maxRecordGapMs ≥ 6 s`, **`routeTargetMisses > 0` ve `routeTargetMet =
  false`** olarak **raporlandı**; hedef parametresi **5 s'de bırakıldı**, kuyruk taşmadı
  (`dropped = 0`), kayıp kayıtlar `eliminated` ile sayıldı.
- **Kesinti + toparlanma:** 6 dk `status 0` boyunca hiç kabul yok ve hiç kayıp yok;
  toparlanmada **ilk gönderilen = kesintideki EN ESKİ kayıt** (FIFO), backlog **1 s
  kapısı** ile hızla sayfalanır, kuyruk **yüksek su seviyesinde (8)** sınırlı kalır.

### 6) 5 s hedefinin DÜRÜST SINIRI ve belgelenmiş alternatif mimari
- Hedef **ölçülerek** doğrulandı (5.26 s) ancak bu **tek UART** ile şarta bağlıdır:
  gönderim süresi + örnekleme süresi 5 s'yi aşarsa çözünürlük düşer. Kod bunu
  **saklamaz**: süre ölçülür, aralık uyarlanır, hedef "TUTMADI" olarak yazılır.
- **Belgelenmiş alternatif (uygulanmadı):** Traccar OsmAnd kipi **tek istekte tek
  konum** kabul eder; toplu gönderim belgelenmiş **dosya yükleme** (GPX/KML/JSON) +
  modem tarafında **`AT+HTTPDATA` POST** gerektirir. Bu, tek UART'ta **istek sayısını**
  düşürüp 5 s çözünürlüğü koruyabilir; **sunucu yapılandırması ve yük boyutu
  doğrulanmadan uygulanmadı.** İkinci seçenek: hedefi **açıkça** (sessizce değil) 10 s
  yapmak — ölçülen 5.26 s bunu rahat karşılar. **Eşzamanlı AT komutu VARSAYILMAZ.**

### 7) Test/derleme (bu oturum)
- **331/331 native test PASSED** (test_at_client, test_https_test, test_parsers,
  test_track). Yeni: kadans ayrımı/backlog, yarıçap-içi yinelenen zaman koruması,
  aynı-yanıt hızı (+ yabancı komuttan DOLDURULMAMA testi), rota çözünürlüğü taban
  çizgisi, çok dönüşlü rota dönüş korunması, yavaş HTTP hedef raporu, kesinti/toparlanma.
- Dört ortam **SUCCESS**: `-4g` %10.5 (351953 B), `-httpstest` %9.6 (320173 B),
  `-tracktest` %10.3 (344813 B), `-track` %11.2 (**374889 B**), RAM %5.7.
- `git diff --check`: **temiz.** Dal/HEAD değişmedi.

## Yükleme öncesi üretim/tüketim dengesi (2026-10-13, aynı dal/HEAD 96457ff)

> **Durum: YALNIZ HOST TESTLERİ + DERLEME.** Cihaza yükleme, seri monitör, commit/push
> veya sunucu değişikliği YAPILMADI. Gerçek modem/şebeke davranışı doğrulanmadı.

### Ölçüm ≠ kayıt ayrımı (üretim kapasitesi sınırlandı)
- **Artık her ölçüm kayıt değil.** Kayıt yalnız **yeni bilgi taşıyorsa** seçilir: ilk
  nokta, **gerçek dönüş**, **hareket sırasında ≥ `TRACK_LOOP_RECORD_MIN_DIST_M`
  (50 m) mesafe adımı** veya **sabit aralık** (`TRACK_LOOP_RECORD_INTERVAL_MS`,
  60 s). Parkta gereksiz anchor kopyaları **kuyruğa yazılmaz** (yalnız 1/60 s).
- **Üretim bütçesi (token bucket):** `trackpolicy::RecordBudget` — aralık başına
  **1 kredi**, sınırlı başlangıç/patlama payı (`TRACK_LOOP_RECORD_BURST = 4`) ve her
  kayıt için 1 kredi. Kredi bitince nokta **reddedilir ve SAYILIR**
  (`recordsDeferred`); uygun olmayan örnek `recordsDecimated` ile sayılır →
  **hiçbir kayıp sessiz değil.**
- **Ölçülmüş kapasiteye uyarlama:** bütçe aralığı `max(60 s, ÖLÇÜLEN en uzun
  gönderim süresi)` olarak alınır ([`src/tracker.cpp`](src/tracker.cpp:452)), böylece
  üretim **gerçekleşen** gönderim kapasitesini aşamaz. (Varsayılan tek-UART
  ayarında gönderim < 60 s olduğu için aralık 60 s'de kalır; uyarlama ancak ölçülen
  süre 60 s'yi geçerse devreye girer — dürüst sınır budur.)
- **Yüksek su seviyesi (backlog freni):** kuyruk `TRACK_LOOP_RECORD_HIGH_WATER = 8`
  kayda ulaşınca **üretim DURUR** (deferred olarak sayılır) ve backlog gönderim
  kapasitesinde eritilir; en eski kayıtlar ezilmez, kuyruk 48 kapasitesine yaklaşmaz.

### Yük testleri (gerçek koşular, `test/test_track/test_track.cpp`)
- **15 dk hareket + hızlı HTTP 200:** ~15 gönderim (1/60 s), **`dropped = 0`**,
  kuyruk ≤ 8, `pushed == popped + count + dropped`, gönderimler **artan zaman
  damgalı (FIFO)**, `recordsDecimated > 0`, `recordsDeferred > 0` → sağlıklı ağda
  **kuyruk büyümüyor.**
- **Yavaş HTTP 200 (URC 5 s gecikmeli):** gönderim **başarılı ama yavaş**,
  `maxSendDurationMs >= 4 s` ÖLÇÜLDÜ, bütçe aralığı 60 s'de kaldı, `dropped = 0`,
  hesap kimliği tutuyor.
- **Kesinti + toparlanma:** 6 dk `status 0` (belgelenmiş "HTTP yanıtı olmadan
  başarısız") boyunca **hiçbir kayıt kabul edilmedi ve hiçbiri silinmedi**; 15 dk
  toparlanmada **ilk gönderilen kayıt kesinti sonundaki EN ESKİ kayıttır** (FIFO
  eritme), `successCount >= backlog`, `dropped = 0`.
- **Geç gelen yanıt:** sınırlı bekleme bittiği için **dürüst duruş** — hiçbir yanlış
  başarı yok, kayıt kuyrukta kalıyor, hiçbir kayıt kaybolmuyor.
- Toplam: **327/327 test PASSED** (test_at_client, test_https_test, test_parsers,
  test_track).

### Tek UART: denenen kırpma REDDEDİLDİ (kanıtlı)
- **Kanıt:** +HTTPACTION beklemesini kısaltmak **yeni bir arıza modu** ekliyordu:
  yanıt kırpılan süreden sonra gelirse satırda bayat girdi kalıyor ve kanal
  **desenkronize** oluyor (yük testinde ölçüldü) — yani örnekleme kazancı, takibi
  tümden durdurma riskiyle satın alınıyordu. Bu yüzden bekleme **belgelenmiş URC
  süresi** (`HTTPS_TEST_URC_TIMEOUT_MS = 30000`) olarak bırakıldı.
- **Gerçek sınır açıkça:** uzun bir gönderim sırasında örnekleme **durur**; tek UART
  nedeniyle bu kapatılamaz ve **eşzamanlı AT komutu VARSAYILMAZ**. Örnekleme
  önceliği **zamanlama düzeyinde** uygulanır: **vadesi gelmiş örnek her zaman
  gönderimden ÖNCE** alınır. Kalan boşluk `sampleGapMs`/`maxSampleGapMs` ile
  **ÖLÇÜLÜR**; "kesintisiz örnekleme sağlandı" DENMEZ.

### Kuyruk kapasitesinin yeni karşılığı
- Üretim **1 kayıt/60 s** ve boşaltma **1 kayıt/60 s** olduğu için kuyruk normal
  ağda **1–2 kayıt** tutar; kesintide yükselen su seviyesi sayesinde **≤ 8 kayıt**
  (≈ **8 dakikalık** rota) ile sınırlıdır. 48 kayıtlık sert kapasiteye pratikte
  ulaşılmaz; yine de taşma olursa **en eski** kayıt atılır ve **zaman aralığı**
  (`firstDroppedEpoch..lastDroppedEpoch`) ile raporlanır. Kuyruk **RAM'dir**.

### Açık maddeler (kapatılmadı)
- **`+CGNSSINFO` `<speed>`/`<course>` alanları ayrıştırılmıyor:** hareket kanıtındaki
  hız **`+CGPSINFO`** yanıtından gelir, konum ise eşleştirilmiş `+CGNSSINFO`'dan —
  yani hız ile konum **farklı** yanıtlardan eşleştiriliyor. Projenin "tek yanıttan
  eşleştir" ilkesiyle çelişen bu nokta **açık madde** olarak bırakıldı (yük
  testlerinde hız alanı bu nedenle `+CGPSINFO` tarafına yazıldı).
- **Relocation belirsizliği sürüyor:** 20 s'den uzun süren tutarlı bir GNSS sapması
  hâlâ gerçek taşınmadan ayırt edilemez; relocation **çıkarımdır**, kanıt değildir ve
  **hareket moduna geçirmez** (testle doğrulandı).
- Gerçek 2 s / 5 s kadans ve `maxSampleGapMs` değerleri **donanımda ölçülmedi**.

### Derleme (bu oturum) — dört ortam SUCCESS
| Ortam | RAM | Flash |
|---|---|---|
| `esp32-s3-a7670e-4g` | %5.7 (18544 B) | %10.5 (351689 B) |
| `esp32-s3-a7670e-4g-httpstest` | %5.7 (18544 B) | %9.6 (320177 B) |
| `esp32-s3-a7670e-4g-tracktest` | %5.7 (18544 B) | %10.3 (344141 B) |
| `esp32-s3-a7670e-4g-track` | %5.7 (18548 B) | **%11.2 (372897 B)** |

- `git diff --check`: **temiz.** Dal/HEAD değişmedi.

### Tek kontrollü donanım testi planı (yükleme sonrası)
1. **Park ~10 dk:** `records selected/decimated/deferred`, `queue depth`,
   `pushed/sent/held/dropped` ve `sampleGapMs`/`maxSampleGapMs` kaydedilir; kayıt
   üretiminin dakikada ~1 olduğu **doğrulanır** (kuyruk büyümemeli).
2. **Gerçek sürüş ~30 dk:** kayıt sayısı ≈ süre/60 s ± patlama payı; gönderimlerin
   haritada **sırayla** ve tekrarsız oluştuğu KML ile karşılaştırılır.
3. **Uçak modu/şebeke kesintisi ~10 dk:** `queueDropped = 0` ve kesinti sonrası
   **en eski kaydın ilk gönderildiği** doğrulanır; `recordsDeferred` artışı beklenir.
4. **Yavaş şebeke:** `lastSendDurationMs/maxSendDurationMs` ve `maxSampleGapMs`
   okunur; aralık uyarlamasının 60 s'de kaldığı (gönderim < 60 s) teyit edilir.
5. Sonuç tek testle "doğrulandı" sayılmaz; ölçülen değerler bu dosyaya yazılır.

## Devam oturumu (2026-10-13, aynı dal `wip/gnss-quality-gate-20261009`, HEAD 96457ff) — Kuyruk kabul kuralı + relocation zaman tabanı

> **Durum: YALNIZ HOST TESTLERİ + DERLEME.** Cihaza yükleme, seri monitör, commit,
> push veya sunucu değişikliği YAPILMADI. Gerçek modem/şebeke davranışı
> doğrulanmadı; hiçbir gerçek-zaman değeri ÖLÇÜLMEDİ.

### Kapatılan iki kanıtlı kusur (en küçük değişiklikle)
- **Kuyruk, HTTP hatasında da siliniyordu.** Eski koşul `pr.status >= 100 && <= 599`
  idi; yani **404/500 gibi bir HATA yanıtı** kaydı kuyruktan siliyordu. Artık
  **yalnız HTTP 200** kabul edilir (`kAcceptedHttpStatus` —
  [`src/tracker.cpp`](src/tracker.cpp:36), kullanım [`src/tracker.cpp`](src/tracker.cpp:648)).
  Diğer her sonuç (4xx/5xx, 0, çözülemeyen yanıt) kaydı **kuyrukta bırakır** ve
  sınırlı backoff ile yeniden dener; `successCount` artık yalnız 200'leri sayar.
  200 dahi **yalnız taşıma kabulüdür**; sunucu veritabanı/harita kaydı **ayrı
  kanıttır** ve teşhis satırı bunu açıkça yazar.
- **Kısa taşınmada yalnız "tutarlı" küme yetiyordu.** Yön testi koordinat türevli
  bearing'dir (**GNSS course/bearing DEĞİL**: `MovementFix`'te course alanı yoktur,
  [`src/track_policy.h`](src/track_policy.h:189)), ancak 2 s örneklemede **3 tutarlı
  örnek yalnız ~4-6 s** eder; sistematik bir multipath sapması bu pencerede ~25 m'lik
  **yanlış relocation** üretebiliyordu. Artık küme, **ölçülmüş GNSS zamanında da
  sürdürülmelidir**: `relocateMinSpanSec = 20 s`
  ([`src/track_policy.h`](src/track_policy.h:140), [`src/config.h`](src/config.h:324)).
  Kayan pencere **en eski örneği (slot 0) sabit tutar** ve yalnız yeni örnekleri
  kaydırır; böylece bir sonraki örnekleme kadansı ne olursa olsun gerçek ~30 m
  taşınma kanıtlanabilir kalır (aksi hâlde kadans arttıkça kanıt süresi kısalırdı).
  Aynı kural **yarıçap dışı** düşük hızlı kümeye de uygulanır
  ([`src/track_policy.cpp`](src/track_policy.cpp:396), [`src/track_policy.cpp`](src/track_policy.cpp:531)).
  `relocateMinSpanSec = 0` eski davranışı verir.

### Değişen dosyalar (bu devam oturumu)
[`src/track_policy.h`](src/track_policy.h:126), [`src/track_policy.cpp`](src/track_policy.cpp:396),
[`src/tracker.h`](src/tracker.h:77), [`src/tracker.cpp`](src/tracker.cpp:20),
[`src/config.h`](src/config.h:317), [`src/main.cpp`](src/main.cpp:969),
[`test/test_track/test_track.cpp`](test/test_track/test_track.cpp:1939),
[`docs/session-status.md`](docs/session-status.md:6).

### Testler (bu oturum, `pio test -e native` — GERÇEK çıktı `_tmp_native_tests.txt`)
- **319/319 test PASSED** (4 paket): test_at_client PASSED 2.9 s, test_https_test
  PASSED 3.2 s, test_parsers PASSED 7.7 s, test_track PASSED 7.8 s; toplam 21.7 s.
- Yeni senaryolar: `test_displacement_rejects_a_short_consistent_bias` — içinde
  **kontrol** olarak zaman tabanı kapatılır ve aynı 2 s'lik tutarlı sapmanın
  **gerçekten yanlış relocation ürettiği** kanıtlanır; `test_displacement_relocates_a_sustained_carry`
  (relocation tam olarak 20 s dolduğunda, bir kez);
  `test_movement_outside_cluster_needs_a_sustained_displacement`;
  `test_movement_park_return_never_restores_the_start_anchor` (rota bitince anchor
  **son güvenilir konuma** geçer, **eski başlangıca DÖNMEZ**);
  `test_tracker_queue_keeps_the_record_on_a_non_200_answer` (404 ve 500 sonrası kayıt
  korunur, 200'de silinir).

### Derleme (bu oturum) — dört ortam SUCCESS
| Ortam | RAM | Flash | Süre |
|---|---|---|---|
| `esp32-s3-a7670e-4g` | %5.7 (18544 B) | %10.5 (351689 B) | 30.4 s |
| `esp32-s3-a7670e-4g-httpstest` | %5.7 (18544 B) | %9.6 (320177 B) | 26.1 s |
| `esp32-s3-a7670e-4g-tracktest` | %5.7 (18544 B) | %10.3 (344141 B) | 22.4 s |
| `esp32-s3-a7670e-4g-track` | %5.7 (18548 B) | %11.1 (370253 B) | 22.6 s |

- `git diff --check`: **temiz.** Dal/HEAD değişmedi (`...-20261009`, 96457ff).

### Tek UART'ın GERÇEK sınırı (kapatılamaz)
- Modemde **tek UART** vardır; `+HTTPACTION` beklenirken GNSS sorgusu **yapılmaz**
  (belgelenmemiş eşzamanlılık kullanılmaz). Uzun bir HTTPS beklemesi sırasında
  **örnek alınamaz**; kuyruk yalnız **alınmış** örnekleri saklar ve **alınmayan bir
  örneği sonradan kurtaramaz**. Gerçekleşen boşluk `sampleGapMs`/`maxSampleGapMs` ile
  **ölçülür ve raporlanır**; "kesintisiz örnekleme sağlandı" DENMEZ.

### Kuyruk kapasitesinin karşılığı (48 kayıt) — gerçek sayı
- Gönderim kapısı **60 s'de birdir**, yani kuyruk **en çok 1 kayıt/dk** boşaltır.
  Kayıt ise **her kabul edilen örnekte** (artı onay anında geçmiş kayıtları)
  eklenir: 2 s hedef kadansında **30 kayıt/dk**, 5 s kadansında 12 kayıt/dk.
- Sonuç: kuyruk **48 dakikalık rota DEĞİL**, dolu kaldığı sürece **en yeni 48 örneği**
  tutar ≈ **96 s** (2 s kadans) … **~4 dk** (5 s kadans). Dolu kuyrukta **en eski**
  kayıt atılır ve `queueDropped` ile sayılır. Park hâlinde kayıtlar aynı park
  anchor'ının zaman damgalı kopyaları olduğundan atılan en eski kopya rota bilgisi
  taşımaz; **hareket hâlinde** ise atılan kayıt gerçek bir rota noktasıdır.
- **Bu bir tasarım kararı gerektirir** (ör. parkta kayıt seyreltme veya gönderim
  kapısına göre kayıt üretme); bu oturumda **uygulanmadı**, yalnız ölçülüp yazıldı.
- Kuyruk **RAM'dir**: enerji kesilince gönderilmemiş her kayıt kaybolur.

## Önceki oturum (2026-10-13, `wip/gnss-quality-gate-20261009`, HEAD 96457ff) — Örnekleme/gönderim ayrımı + kayıt kuyruğu

> **Durum: YALNIZ HOST TESTLERİ + DERLEME.** Cihaza **yükleme, seri monitör, commit,
> push veya sunucu değişikliği YAPILMADI.** Gerçek modem/şebeke davranışı
> doğrulanmadı; aşağıdaki 2 s / 5 s değerleri **ÖLÇÜLMEDİ**, yalnız **hedeftir.**

### Düzeltilen davranış (tek bütünleşik değişiklik)
- **Readiness önbelleği:** doğrulanmış hazırlık akışı bir kez çalışır ve
  `Status::gnssReadyCached` ile hatırlanır (`gnss_time::Plan::readinessVerified`).
  Normal örneklerde uzun READY/probe turu **yapılmaz**. Bir **terminal ERROR / ERROR
  fırtınası** (`Result::readinessInvalid`) önbelleği **geçersiz kılar** ve tam akış
  yeniden çalışır. Sınırlı recovery/desync korunur.
- **Örnekleme ve hareket kararı 60 s gönderim kapısından AYRILDI:** örnek kendi
  kadansında (hedef: park 2 s, hareket 5 s) alınır; gönderim kapısı yalnızca
  **kuyruktan** bir kaydın ne zaman gönderileceğini belirler.
- **Hareket kararı her kabul edilen örnekte** verilir. `MOVING-CONFIRMED` /
  `RELOCATED-STATIONARY` anında, bekletilen adayların **sıralı geçmişi**
  (`MovementResult::history*`) kuyruğa yazılır: **rota başı kaybolmaz.**
- **Kısa taşınma (yarıçap İÇİNDE, ör. ~30 m ofise yürütme):** park filtresi korunur;
  hareketi **birkaç zaman sıralı, birbiriyle tutarlı ve AYNI yönde** kaliteli ölçüm
  kümesiyle değerlendirir (`relocateMinM` / `relocateClusterM` /
  `relocateBearingSpreadDeg`). Park **gürültüsü** anchor etrafında sıçrar, böyle bir
  küme oluşturmaz → anchor kaymaz. **Yarıçap küçültülmedi.**
- **Dönüşlerde ek nokta:** yeterli **mesafe + hız + baş değişimi** birlikte sağlanırsa
  (`trackpolicy::isTurn`) dönüş sayılır; **düşük hızdaki gürültülü bearing dönüş
  sayılmaz.**
- **Sabit kapasiteli RAM kuyruğu** (`trackpolicy::TrackQueue`, 48 kayıt): kayıt
  **zaman + konum + kalite** (+ park-filtreli anchor mı, gerçek GNSS mi) birlikte
  saklanır. **FIFO** gönderim; başarısız gönderimde kayıt **silinmez** (peek → yalnız
  HTTP 2xx'te pop), sınırlı retry/backoff. **Dolu kuyrukta en eski kayıt atılır** ve
  `queueDropped` ile **sayılır** (kayıp politikası açık). **RAM kuyruğu enerji
  kesilince KAYBOLUR** — bu sınır açıkça raporlanır.
- **Tek modem UART sahibi:** eşzamanlı AT komutu çalıştırılmaz; **HTTPACTION
  beklerken GNSS sorgusu YAPILMAZ** (belgelenmemiş eşzamanlılık varsayılmaz). Uzun
  HTTPS işleminin ölçümü engellemesi **tek UART** nedeniyle tamamen kapatılamaz
  (belgelenmiş paralel AT yoktur); engellenme süresi **`maxSampleGapMs` ile ÖLÇÜLÜP
  raporlanır** — "kesintisiz örnekleme sağlandı" DENMEZ.
- **Kalite eşikleri** (3D + ≥6 uydu + HDOP ≤ 2.5 + PDOP ≤ 4.0) ve **TLS context 2 /
  ISRG Root X1** doğrulaması **değişmedi**; park-filtreli anchor ile gerçek GNSS
  ölçümü sayaçlarda ayrılır (`anchorFilteredRecords` / `realGnssRecords`).
- **Koordinatsız metrikler:** örnekleme aralığı + en uzun ölçüm boşluğu, hareket
  teyit süresi, rota kayıt sayısı, kuyruk derinliği/kayıp/retry, HTTP sonucu.

### Testler (bu oturum, `pio test -e native`)
- **314/314 PASSED** (test_at_client, test_https_test, test_parsers, test_track).
  Yeni anlamlı senaryolar: kuyruk FIFO + taşma/kayıp sayacı; dönüş eşikleri (yavaş
  gürültü dönüş DEĞİL); kısa taşınma ile park gürültüsünün ayrılması; hareket
  teyidinin sıralı geçmişi; **HTTP hatasında kuyruğun korunması + sıralı gönderim**;
  desync'te kaydın korunması; **readiness önbelleğinin terminal ERROR sonrası
  geçersizleşmesi** ve yeniden doğrulanması; tracker seviyesinde kısa taşınmanın
  park anchor'ını yeniden kurması.

### Derleme (bu oturum)
- Dört ortam **SUCCESS**: `esp32-s3-a7670e-4g` (Flash %10.5), `...-httpstest` (%9.6),
  `...-tracktest` (%10.3), `...-track` (RAM %5.7 ≈ 18548 B, Flash %11.1 ≈ 369777 B).
- `git diff --check`: **temiz.** Dal/HEAD değişmedi (`...-20261009`, 96457ff).

### Gerçek zaman hedeflerinin SINIRI
- 2 s / 5 s / hareket teyit süresi ve en uzun ölçüm boşluğu **donanımda ölçülmedi**;
  hedef değerlerdir. Gerçekleşen değerler `sampleGapMs` / `maxSampleGapMs` /
  `lastMovementConfirmMs` ile cihazda okunacaktır.

### Tek kontrollü saha testi planı (öneri)
1. Firmware `...-track` cihaza yüklenir (bu görev kapsamı DIŞINDA).
2. Park halinde ~5 dk: `sampleGapMs`/`maxSampleGapMs`, kuyruk derinliği ve anchor
   sabitliği kaydedilir.
3. Motosiklet gerçekten sürülür: hareket teyit süresi (`lastMovementConfirmMs`),
   rota kayıt sayısı, dönüş kayıtları ve HTTP sonucu not edilir.
4. **Kontrollü kısa taşınma** (ör. cihaz ~30 m yürütülür): anchor'ın **yeni**
   konuma geçtiği ve eski başlangıç anchor'ına DÖNMEDİĞİ doğrulanır.
5. KML ile karşılaştırma: tekrar eden sabit koordinatlar azalmalı; en büyük ardışık
   boşluk küçülmeli. Sonuç yalnız bu tek testle "doğrulandı" sayılmaz.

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

## Bugünkü oturum (2026-10-09, devam) — Sürekli takip firmware'i (USB saat gerektirmeyen)

### Gereksinimler (uygulandı)

- **USB saat girişi gerekmez:** firmware laptop'tan `TIME:<epoch>` beklemez; GNSS
  UTC'sini modemin kendi GNSS motorundan alır ve modem saatini (`AT+CCLK`) bu
  UTC'den ayarlar/doğrular. Wi-Fi/NTP yok; gömülü sabit tarih yok.
- **En fazla 60 saniyede bir taze gerçek konum:** `tracker::run()` sürekli döngü
  çalıştırır; en fazla `TRACK_LOOP_SEND_INTERVAL_SEC = 60` saniyede bir konum
  gönderilir. Tazelik, son geçerli GNSS UTC'sinden ilerletilen GÜNCEL referansa
  göre değerlendirilir (tek başlangıç epoch'una göre değil).
- **Hedef:** `https://motosiklet-takip.duckdns.org/ingest`, kimlik `tuareg660-01`.
- **TLS context 2 + ISRG Root X1 (CA X1):** mevcut doğrulanmış akış yeniden
  kullanılır (TLS1.2, authmode=1, SNI=1, ignorelocaltime=0; doğrulama kapatılmaz).
- **Sunucu kökü (web root) yalnızca açılışta bir kez** kontrol edilir (HTTP 200);
  her gönderimden önce tekrarlanmaz (`posreport::Options::requireRootOk = false`).
- **Mevcut teşhis ortamları korundu:** `esp32-s3-a7670e-4g`,
  `esp32-s3-a7670e-4g-httpstest`, `esp32-s3-a7670e-4g-tracktest` **değiştirilmedi**.
- **Sınırlı davranış:** her GNSS edinimi <= 10 dk; fix yoksa döngü durmaz, GNSS
  açık bırakılıp sınırlı aralıkla yeniden denenir; ağ hatasında artan ve
  **sınırlı** backoff; AT kanalı desenkron olursa döngü **temiz durur** (otomatik
  yeniden başlatma yok). APN/PDP değiştirilmez; sertifika dosyaları silinmez.
- **Gizlilik:** koordinat URL'si, ham GNSS yanıtları, IMEI ve sırlar **hiç
  loglanmaz**; yalnızca durum/kod/tazelik/sayaç raporlanır. Hostname
  doğrulamasının negatif testi olmadan **kanıtlandı denmez**.

### Kod (yeni / değişen)

- [`src/track_policy.h`](src/track_policy.h) / [`src/track_policy.cpp`](src/track_policy.cpp):
  saf, donanımsız zamanlama/tazelik politikası (wraparound güvenli süre, epoch
  projeksiyonu, fix sınıflaması, 60 s kapısı, sınırlı backoff, uyku kırpma).
- [`src/tracker.h`](src/tracker.h) / [`src/tracker.cpp`](src/tracker.cpp):
  `step()` tek sınırlı döngü; `run()` desenkron olana kadar sürekli çalışır.
- [`src/main.cpp`](src/main.cpp) (`DIAG_TRACK_LOOP`): `runTrackLoop()` ve
  URL'siz durum yazdırma.
- [`src/position_report.h`](src/position_report.h) / [`src/position_report.cpp`](src/position_report.cpp):
  `requireRootOk` seçeneği eklendi (varsayılan true; sürekli takip false geçer).
- [`src/config.h`](src/config.h): `TRACK_LOOP_*` sabitleri.
- [`platformio.ini`](platformio.ini): `[env:esp32-s3-a7670e-4g-track]`
  (`-D DIAG_TRACK_LOOP=1`) ve `[env:native]` kaynak filtresine yeni dosyalar.
- [`test/test_track/test_track.cpp`](test/test_track/test_track.cpp): yeni test
  paketi (politika + `tracker::step()` entegrasyonu, betikli akış + sanal saat).

### Bu oturumdaki gerçek sonuçlar

- `platformio test -e native`: **230/230 test PASSED**
  (test_at_client, test_https_test, test_parsers, test_track).
- Dört cihaz ortamı derlemesi **SUCCESS**: `esp32-s3-a7670e-4g`,
  `esp32-s3-a7670e-4g-httpstest`, `esp32-s3-a7670e-4g-tracktest`,
  `esp32-s3-a7670e-4g-track` (track: RAM %5.7 ≈ 18544/327680 B,
  Flash %9.8 ≈ 327397/3342336 B).
- `git diff --check`: **temiz**.
- **Yükleme (upload), commit/push ve seri monitör açma YAPILMADI.** Donanım testi
  yapılmadı; sonuçlar yalnızca host testleri ve derleme sonuçlarıdır; gerçek
  modem/GNSS/şebeke davranışını doğrulamaz.

## Bugünkü oturum (2026-10-09, devam 2) — GNSS ediniminde kalıcı DESYNC düzeltmesi

### Belirti (gerçek donanım, iki ayrı açılış)

- Açılışta `[stage] acquire GNSS fix + UTC` -> `GNSS readiness (verified flow)`
  -> `poll AT+CGPSINFO for UTC time` aşamasında durdu; ardından
  `last step: DESYNCED`, `reason: AT channel desynchronised during GNSS acquisition`,
  `send attempts: 0`, `successful sends: 0`.

### Kesin kök neden

- [`AtClient::sendOnce()`](src/at_client.cpp:259) bir **timeout** veya **yanıt
  taşması** ile biten her denemede **kalıcı** `_desynced` latch'ini kurar; bu latch
  **yalnızca cihaz yeniden başlatılınca** temizlenir ve sonraki tüm `send()`
  çağrıları hiçbir şey göndermeden reddedilir.
- [`gnss_time::run()`](src/gnss_time.cpp:319) içindeki `AT+CGPSINFO` yoklama
  döngüsü `retries=0` ile çağrılıyordu; GNSS motoru meşgulken **tek bir gecikmeli
  yanıt** (geçici durum) latch'i kuruyor, sonraki turda `at.desynchronized()`
  `true` dönüyor ve modül kalıcı `DESYNCED` olarak duruyordu. Yani "fix yok" veya
  tek bir poll zaman aşımı **yanlışlıkla kalıcı desync** sayılıyordu.
- Hazırlık (readiness) akışındaki `AT+CGNSSPWR?`/`AT+CGNSSPWR=1` probe'ları da
  aynı sınıf hataya açıktı (tek timeout -> kalıcı duruş).

### Düzeltme (sınırlı, güvenli toparlanma)

- Yeni [`AtClient::tryResync()`](src/at_client.cpp:646): latch kurulduysa (1)
  bayat girdiyi **sınırlı** boşaltır (`silenceMaxWaitMs`), (2) yalnızca sabit
  `AT` gönderir, (3) başarı için **TEMİZ bir OK** ister — yanıtta `AT` echo'su
  dışında bir payload satırı varsa (örn. geç gelen `+CGPSINFO: ... OK`) senkron
  **kanıtlanmış sayılmaz** ve latch **kurulu kalır**. Deneme sayısı
  `retryCap+1` ile sınırlıdır; başarısızlıkta hiçbir şey gönderilmez.
- [`gnss_time::run()`](src/gnss_time.cpp:158) artık sınırlı bir toparlanma bütçesi
  (`Plan::maxResyncs`, `resyncTimeoutMs`, `resyncTries`) kullanır: el sıkışma,
  hazırlık akışı, probe ve `AT+CGPSINFO` poll yollarında latch oluşursa bütçe
  dahilinde resync denenir; **kanal yeniden doğrulanırsa arama devam eder**,
  doğrulanamazsa dürüstçe `desynced=true` ile durur (yeni komut gönderilmez,
  reset döngüsü yok). Başarılı resync sayısı `Result::resyncs` ile raporlanır.
- [`tracker::handshake()`](src/tracker.cpp:31) da tek bir `AT` timeout'unda bir kez
  sınırlı resync dener (defense-in-depth).
- **10 dakikalık bütçe** dolduğunda poll döngüsü normal biçimde biter
  (`timeFound=false`, `desynced=false`) ve tracker **kontrollü**
  `FixUnavailable` + backoff akışına geçer.
- **Başarılı konum yolu değişmedi:** GNSS UTC, TLS context 2/ISRG Root X1,
  `/ingest`, en fazla 60 sn'de bir taze konum, root kontrolü yalnız açılışta bir
  kez; koordinat/URL/IMEI/sır loglanmaz.

### Değişen dosyalar

- [`src/at_client.h`](src/at_client.h) / [`src/at_client.cpp`](src/at_client.cpp):
  `tryResync()` + temiz-OK doğrulaması (`isCleanAtAck`).
- [`src/gnss_time.h`](src/gnss_time.h) / [`src/gnss_time.cpp`](src/gnss_time.cpp):
  resync Plan alanları, `Result::resyncs`, sınırlı `recover()` entegrasyonu.
- [`src/tracker.h`](src/tracker.h) / [`src/tracker.cpp`](src/tracker.cpp):
  resync Config alanları, handshake toparlanması, Gnss Plan'a aktarım.
- [`src/config.h`](src/config.h): `TRACK_LOOP_GNSS_MAX_RESYNCS`,
  `..._RESYNC_TIMEOUT_MS`, `..._RESYNC_TRIES`.
- [`src/main.cpp`](src/main.cpp): yeni ayarların `runTrackLoop()`'a bağlanması.
- Testler: [`test/test_at_client/test_at_client.cpp`](test/test_at_client/test_at_client.cpp),
  [`test/test_https_test/test_https_test.cpp`](test/test_https_test/test_https_test.cpp),
  [`test/test_track/test_track.cpp`](test/test_track/test_track.cpp).

### Bu oturumdaki gerçek sonuçlar

- `platformio test -e native`: **239/239 PASSED** (önceki 230; +9 yeni senaryo:
  tek poll timeout -> resync -> arama devam; resync başarısız -> dürüst DESYNCED;
  bütçe dolunca fix yok -> kontrollü retry; art arda iyi biçimli no-fix cevapları;
  ve `tryResync`'in temiz-OK/başarısızlık/sınır davranışları).
- Dört cihaz ortamı **SUCCESS**: `esp32-s3-a7670e-4g` (Flash %10.4),
  `esp32-s3-a7670e-4g-httpstest` (%9.6), `esp32-s3-a7670e-4g-tracktest` (%9.8),
  `esp32-s3-a7670e-4g-track` (RAM %5.7 ≈ 18544/327680 B, Flash %9.8 ≈ 328553 B).
- `git diff --check`: **temiz**.
- **Upload, seri monitör, commit ve push YAPILMADI.**

### Gerçek cihazda yeniden ölçülecek adım

- Yeniden derlenen `esp32-s3-a7670e-4g-track` COM3'e yüklenir; cihaz açılırken
  `[stage]` akışı izlenir. Beklenen: `poll AT+CGPSINFO for UTC time` aşamasında
  tek bir gecikmede artık durmaz; resync satırı görülür ve DÜZELİRSE arama sürer;
  fix yoksa 10 dk sonunda `NOT_DUE`/retry akışına geçer, `DESYNCED` yalnız
  gerçekten yeniden doğrulanamazsa görülür. Koordinat/URL loglanmaz.

### Gerçek donanım sonucu (2026-10-09, COM3) — resync doğrulandı (fix/konum yok)

- Cihaz: COM3, `VID:PID=1A86:55D3`, `SER=5B90154829` (CH343).
- **Eski firmware:** iki ayrı açılışta GNSS edinimi sırasında **kalıcı DESYNCED**
  oldu (kök neden yukarıda).
- **Düzeltilmiş firmware** COM3'e yüklendi; esptool dört flash bölgesinde de
  `Hash of data verified.` bildirdi.
- **Yeni açılış:** seri çıktıda
  `[stage] GNSS AT resync (bounded drain + re-handshake)` görüldü ve cihaz
  **kalıcı DESYNCED olmadan** yeniden `acquire GNSS fix + UTC` akışına devam etti.
  Bu, sınırlı resync'in gerçek donanımda çalıştığını ve tek bir gecikmenin artık
  kalıcı duruşa dönüşmediğini **doğrular**.
- **Henüz doğrulanmadı:** ofis ortamında geçerli GNSS fix ve konum gönderimi
  **görülmedi**; bu nedenle **sürekli HTTP gönderimi başarılı sayılmaz** (açık
  gökyüzü/iyi görünürlükte ayrıca doğrulanmalıdır). Hostname doğrulamasının
  negatif testi de yoktur.
- Gizlilik: bu kayıtta gerçek koordinat, URL, IMEI veya sır yoktur.

## Bugünkü oturum (2026-10-09, devam 3) — Sürekli takip doğrulaması (gerçek donanım, COM5)

- **Sürekli takip firmware'i COM5'te çalıştı** (`esp32-s3-a7670e-4g-track`).
- Logda **beş konum gönderim döngüsü** görüldü.
- Kullanıcı **Traccar'da veri saatinin ilerlediğini** doğruladı (kayıtlar zaman
  içinde ilerliyor).
- **UTC GNSS'ten alındı**; bu akışta **USB `TIME_REQUEST` gerekmedi**.
- **TLS context 2 / ISRG Root X1** kullanıldı (TLS1.2, authmode=1, SNI=1,
  ignorelocaltime=0; doğrulama kapatılmadı).
- **GNSS readiness kurtarma düzeltmesi:** hazırlık `NOT ready` olduğunda artık
  uzun `AT+CGPSINFO` poll'u atlanır; **ilk hazırlık hatasında açılış başına en
  fazla BİR kontrollü power-cycle** uygulanır (OFF doğrulanmadan ON yok; gerçek
  desync'te güç komutu yok). Tanı olarak başlangıç güç durumu ve iki readiness
  probe'unun terminal sonucu (answered/rejected/inconclusive) koordinatsız loglanır.
- **Bu logda ölçülmeyenler:** her gönderimin **HTTP durum kodu** ve **tam 60
  saniyelik aralık** ölçülmedi (yalnız beş döngü ve ilerleyen veri saati gözlendi).
- **Henüz yapılmadı:** **enerji kesip yeniden başlatma** ve **ofis testi**.
- Gizlilik: bu kayıtta gerçek koordinat, URL, IMEI veya sır yoktur.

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

## GNSS kalite ayrıştırma düzeltmesi + sabitlik (stationary) doğrulaması (2026-10-10, COM5)

> **Durum: DONANIMDA GERÇEKLEŞTİRİLDİ (2026-10-10, COM5).** Gerçek koordinat,
> KML veya ham cihaz yanıtı burada kaydedilmedi.

- **AT+CGNSSINFO parser uyumluluğu:** Foreign/Galileo dizilimi (mode + dört
  takımyıldız sayacı) ve **boş uydu-sayacı alanı** desteklenir hale getirildi;
  boş sayaç "bildirilmemiş" sayılır (görünür toplamı bozmaz). Ayrıca cihazın
  CGNSSINFO koordinatlarını **ondalık derece** olarak raporladığı ölçüldü ve
  yalnız CGNSSINFO için **sınırlı bir ondalık-derece ayrıştırıcısı** eklendi
  (enlem ≤90, boylam ≤180, 1..9 ondalık hane; yön N/S + E/W). İki koordinat
  **aynı biçimde** olmalıdır; karışık çift sessizce kabul edilmez.
- **AT+CGPSINFO ayrıştırması KORUNUYOR** (`parseDdmm` ve CGPSINFO yolu
  değiştirilmedi); `(0,0)` gönderim koruması korundu.
- **Kalite eşikleri / TLS / hareket filtresi değiştirilmedi.**
- **Host testleri:** `platformio test -e native` → **289/289 PASSED**.
- **Derleme:** `esp32-s3-a7670e-4g-track` → **SUCCESS**.
- **COM5 yüklemesi:** bir kez; esptool **dört** flash bölgesinde
  `Hash of data verified.` bildirdi.
- **Cihaz sonucu:** kalite alanları **tanındı** (`qsend=OK, line=yes,
  fields=17, q=5, diag=ok`); fix mode **3 (3D)**, bildirilen uydu toplamı
  **32–35**, PDOP **5.8–6.4**, HDOP **3.5–4.1**. Düşük DOP'lu örnekler gerçek
  gerekçeyle (**"HDOP too high"**) reddedildi; daha iyi fix'ler kabul edildi.
  **Üç kaliteli fix ile medyan anchor kuruldu** ve bir konum gönderimi denendi.
- **Kullanıcı doğrulaması:** kullanıcı, Traccar'da **konum zamanının
  ilerlediğini** doğruladı.
- **İncelenen KML:** 10 kaydın koordinatları **aynı**; kayıtlar arası mesafe
  **0 m**. Bu, **sabitlik (stationary) testinin başarısıdır**; **mutlak konum
  hatasının sıfır olduğu** veya **hareket testinin tamamlandığı** anlamına
  GELMEZ.
- **Henüz yapılmadı:** **beş ölçümlü ağırlıklı ortalama** uygulanmadı; **HTTP
  kodları ve tam gönderim aralığı** bu son gözlemde ölçülmedi; **hareket testi**
  ve **hostname negatif testi** yapılmadı.

## Başlangıç anchor doğruluğu — eşleşmiş örnekler + çağrı başına 1 örnek (2026-10-12, COM5)

> **Durum: DONANIMDA GERÇEKLEŞTİRİLDİ (2026-10-12, COM5).** Gerçek koordinat, KML
> dosyası, ham modem yanıtı veya sır burada kaydedilmedi.

### Tasarım (uygulandı)

- **Aynı CGNSSINFO ölçümünden konum + kalite + DOĞRULANMIŞ zaman:**
  [`src/gnss_time.cpp`](src/gnss_time.cpp) içinde `AT+CGPSINFO` artık yalnızca
  "fix var mı" sondasıdır; kullanılan konum, kalite **ve** zaman **aynı**
  `AT+CGNSSINFO` yanıtından alınır ([`parseCgnssInfo`](src/parsers.cpp) `keepFix`).
  Konum+kalite eşleşmiyorsa ya da yanıtın kendi `<date>,<utc>` alanı eksik/geçersizse
  örnek hiç kullanılmaz (sayılır ve raporlanır); başka bir komutun zamanı yerine
  konmaz. Tekrarsızlık ve tazelik bu doğrulanmış zaman üzerinden yürür.
- **Çağrı başına 1 örnek, çağrılar arasında 5 farklı zaman:** her sınırlı GNSS
  kazanımı en fazla **bir** eşleşmiş örnek alır ve onu **anında** kalıcı tahminciye
  aktarır ([`src/tracker.cpp`](src/tracker.cpp) `gp.qualitySampleGoal = 1`); anchor
  beş **farklı GNSS zamanına** ait örnekten **birden çok çağrıda** birikir. Anchor
  yokken TLS sağlama ve web-root kontrolü **tekrarlanmaz** (anchor kapısı onların
  önüne alındı), böylece örnek toplama gecikmez; bu iki adım anchor kurulduğu
  çağrıda bir kez çalışır.
- **Aykırı eleme + sınırlı HDOP ağırlıklı anchor** ([`src/track_policy.cpp`](src/track_policy.cpp)):
  merkez eksen-başına **medyan**; aykırı = merkezden hem 5 m tabandan hem
  3 × (medyan uzaklık) eşiğinden büyük olan örnek; kalan en az 3 tutarlı örnek;
  anchor **HDOP ağırlıklı ortalama** (HDOP 0.8–5.0 aralığına kırpılır, paylar
  normalleştirilir, hiçbir örnek toplam payın %50'sini geçemez) yerel metre
  düzleminde hesaplanıp dereceye geri izdüşürülür. Pencere hem süreyle (15 dk) hem
  **örneklerin kendi doğrulanmış GNSS zamanlarıyla** sınırlıdır; tutarsız pencere
  atılır ve asla tahmin edilmiş bir nokta üretilmez.
- **Kalite eşikleri gevşetilmedi** (3D + ≥6 uydu + HDOP ≤ 2.5 + PDOP ≤ 4.0 aynen);
  düşük kaliteli konum gönderilmez.

### Doğrulama (bu oturumda)

- `pio test -e native`: **304/304 PASSED** (4 paket). Yeni senaryolar: aynı GNSS
  zamanının iki kez sayılmaması, aykırı örneğin ortalamayı bozmaması, yetersiz/
  tutarsız kümenin anchor kurmaması, örnek zamanlarıyla pencere atılması, eksik/
  geçersiz zamanlı örneğin reddi ve geçici TLS hatasında anchor'ın korunması.
- `pio run -e esp32-s3-a7670e-4g-track`: **SUCCESS** (RAM %5.7, Flash %10.9).
- **COM5 yüklemesi (bir kez):** port listeden doğrulandı (`VID:PID=1A86:55D3`,
  `SER=5B90154829`); esptool **dört** flash bölgesinde de
  `Hash of data verified.` bildirdi.
- **Tek 300 s izleme penceresi (DTR/RTS kapalı, 115200 8N1, tx yok):**
  - Aynı CGNSSINFO ölçümünden konum+kalite+zaman kabulü **doğrulandı**
    (log bunu `time=cgnssinfo` olarak ayırt eder).
  - Anchor örnekleri **1/5 → 2/5 → 3/5 → 4/5 → anchor kuruldu**; anchor **5 tutarlı
    örnekten**, **aykırı 0**, **yayılım 42.1 m**, HDOP 1.4/2.0/2.5 (min/ort/maks).
  - İlk gerçek gönderim **HTTP 200** (attempt 1, accepted 1).
  - Sayaçlar: **tekrar zaman 0**, **eşleşmeyen/eksik-zaman reddi 0**, kalite reddi
    **10**, pencere atılması **0**, **DESYNC yok**, yeniden başlama yok.
  - TLS sağlama ve web-root kontrolü pencerede **birer kez**, yalnız anchor
    kurulduktan sonra (gönderimden hemen önce) çalıştı.
- **Kullanıcının KML karşılaştırması (tek açılış):** başlangıç anchor hatası
  **47.4 m → 29.0 m**. Bu **tek açılışlık bir gözlemdir ve doğruluk garantisi
  değildir**: ortalama yalnız **rastgele** hatayı azaltır, tüm örneklerde ortak
  **sistematik** hatayı (çok yollu yansıma, anten ofseti, datum) gidermez.

### Henüz doğrulanmadı

- **Kesintisiz pil süresi** (pil ile uzun süreli çalışma) ölçülmedi.
- **Gerçek hareket testi** (sürüş/rota) yapılmadı; yalnız sabitlik (stationary)
  davranışı gözlendi.
- Hostname doğrulamasının **negatif testi** hâlâ yok.
- Önceki oturumun "beş ölçümlü ağırlıklı ortalama uygulanmadı" maddesi bu oturumla
  kapatıldı; "HTTP kodları ölçülmedi" maddesi de bu oturumda ölçüldü (200).

## Kapsam Dışı / Not

- Bu kayıt bir doğrulama veya onay beyanı değildir; yalnızca çalışma durumunu
  belgeler.
- AT kanal politikası, pin/baud/flash ayarları bu görevde değiştirilmedi.
- Commit/push ve cihaz yüklemesi yapılmadı.
