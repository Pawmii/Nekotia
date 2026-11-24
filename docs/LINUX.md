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
