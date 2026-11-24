# Linux-программы в Nekotia

Ядро запускает статические x86_64-бинарники Linux без изменений: musl или glibc, без динамического загрузчика.
Так в Nekotia попадают готовые программы на C — первая цель здесь браузер (NetSurf).

## Как это устроено

- **Кто есть кто.** Программы Nekotia несут ELF-заметку `Nekotia` (`runtime/user/crt0.S`). Бинарник без неё
  загружается как Linux-программа (`proc::Process::linux_abi`). Static-PIE кладётся на `0x40000000`,
  бинарники с `PT_INTERP` (динамические) отвергаются.
- **Старт.** На стеке, как у Linux: `argc`, `argv`, `envp` (`PATH`, `HOME`, `TERM`, `LANG`,
  `SSL_CERT_FILE`), `auxv` (`AT_PHDR`, `AT_PAGESZ`, `AT_ENTRY`, `AT_RANDOM` и др.). Над образом — куча `brk`
  до 1 ГиБ (страницы появляются при первом касании).
- **Системные вызовы.** Номера и структуры Linux переводятся в `runtime/src/core/linux.cpp`: файлы и каталоги
  (`stat`, `getdents64`, `fcntl`, `pipe2`, `poll`/`select`), память (`brk`, `mmap` анонимная и файлов,
  устройства вроде `/dev/fb0` отображаются по-настоящему), потоки (`clone` с TLS, `futex`, `set_tid_address`),
  время (`clock_gettime` из RTC и таймера), сокеты AF_INET TCP/UDP поверх сетевого стека ядра (DNS musl
  работает через `/etc/resolv.conf`, который ядро пишет после DHCP), `getrandom` и `/dev/urandom` (ChaCha20 с
  ключом из RDRAND или джиттера TSC), терминальные `ioctl` на консоли.
- **Чего пока нет.** `fork`/`execve`, обработчики сигналов (работают действия по умолчанию и `SIG_IGN`),
  AF_UNIX и IPv6, `epoll`, неблокирующий `connect` (соединение устанавливается сразу).

## Тулчейн

```sh
make ports        # ports/musl.sh: musl 1.2.5 в build/sysroot и обёртки build/sysroot/bin/neko-cc, neko-c++
build/sysroot/bin/neko-cc hello.c -o hello    # clang --target=x86_64-linux-musl, статически, lld
```

Исходники скачиваются в `build/ports/src` и сверяются с sha256 из скрипта. Тестовые программы из
`tests/linux/*.c` собираются этим тулчейном и попадают в `/bin` (если тулчейн есть). `linuxtest` гоняет
самотест ядра; `linuxtest net` дополнительно проверяет DNS и HTTP до example.com.

## Порты

```sh
make ports-all    # curl и NetSurf со всеми зависимостями (долго: ~10 минут), затем make iso / make run
```

| Порт | Что это | В системе |
|---|---|---|
| `ports/musl.sh` | libc для всех портов | — |
| `ports/zlib.sh`, `libpng.sh`, `libjpeg.sh`, `expat.sh` | библиотеки | — |
| `ports/mbedtls.sh` | TLS 1.2/1.3 | — |
| `ports/curl.sh` | HTTP(S)-клиент, корневые сертификаты curl.se | `/bin/curl`, `/etc/ssl/cert.pem` |
| `ports/netsurf.sh` | браузер NetSurf 3.11 | `/bin/netsurf`, `/usr/share/netsurf` |
| `ports/gperf.sh` | утилита сборки (для хоста) | — |

### Браузер

NetSurf — браузер со своим движком HTML/CSS, JavaScript на Duktape, картинками PNG/JPEG/GIF/BMP/SVG и HTTPS
через curl + Mbed TLS. Его фреймбуферный интерфейс рисует через libnsfb; для Nekotia добавлен бэкенд
`ports/netsurf/nekotia.c`: это окно рабочего стола по оконному протоколу (`sdk/Nekotia.Gui/Protocol.cs`), с
двойной буферизацией, мышью, клавиатурой (позиции клавиш US) и изменением размера. Протоколу нужны родные
вызовы Nekotia (IPC, общая память), и Linux-слой пропускает их по номерам `0x4E00 + n`.

Запуск: «Browser» в меню `nekowm` или `netsurf https://en.wikipedia.org` из терминала.

Ограничения: NetSurf не исполняет современный JavaScript, поэтому YouTube и похожие приложения показывают
пустую страницу; ввод кириллицы в поля пока не работает (раскладка US).
