# C HTTP Server

POSIX socket API ve pthread ile sıfırdan yazılmış küçük bir HTTP/1.1 statik dosya sunucusu (Linux).

## Özellikler

- `GET` ile `www/` altından statik dosya sunma
- `200`, `400`, `403`, `404`, `405` durum kodları
- Bağlantı başına bir thread, en fazla 64 eşzamanlı istemci (semaphore)
- Mutex korumalı `access.log`, kontrol karakteri temizleme
- `..` içeren yolları reddetme, soket zaman aşımları

## Mimari

```mermaid
flowchart TD
    C[İstemci] -->|TCP| A[Ana thread: accept]
    A --> S{Boş slot var mı?<br>semaphore}
    S -->|evet| T[İstemci thread'i]
    S -->|hayır| W[Bekle]
    W --> S
    T --> P[İsteği oku ve ayrıştır]
    P --> F[www/ dosyası veya hata yanıtı]
    F --> L[access.log<br>mutex]
    L --> E[Soketi kapat, slotu bırak]
```

## Derleme ve çalıştırma

```bash
make
./server          # veya ./server 9000
```

Sunucu yalnızca `127.0.0.1` dinler ve proje kök dizininden çalıştırılmalıdır.

## Örnekler

```bash
curl -i http://127.0.0.1:8080/
curl -i http://127.0.0.1:8080/yok
curl -i -X POST http://127.0.0.1:8080/
```

## Testler

```bash
make test         # bash ve curl gerekir
```

## Bilinen sınırlamalar

- Keep-alive yok, her yanıttan sonra bağlantı kapanır.
- URL kod çözme (`%20` gibi) yok.
- `www/` içindeki symlink'ler dışarıyı gösterebilir.
- Zaman aşımı her `recv` için ayrı olduğundan Slowloris tarzı istemciler slotları tutabilir.
