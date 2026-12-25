<div align="center">

```
   /\_/\
  ( o.o )
   > ^ <
```

# Nekotia

**Операционная система для x86_64, у которой ядро и программы написаны на C#.**

[![ci](https://github.com/Pawmii/Nekotia/actions/workflows/ci.yml/badge.svg)](https://github.com/Pawmii/Nekotia/actions/workflows/ci.yml)
![x86_64](https://img.shields.io/badge/arch-x86__64-blue)
![BIOS + UEFI](https://img.shields.io/badge/boot-BIOS%20%2B%20UEFI-blueviolet)
[![license](https://img.shields.io/badge/license-noncommercial-lightgrey)](LICENSE)

<img src="docs/images/boot.png" alt="Nekotia после загрузки: сообщения ядра, самотест, сеть и диск" width="820">

</div>

Nekotia — настоящее ядро: оно загружается в QEMU или на железе, само управляет памятью, прерываниями,
процессорами и устройствами. При этом почти всё, что выше аппаратного уровня — shell, драйвер клавиатуры, стек
TCP/IP, `/proc`, системные вызовы, утилиты, — написано на C#.

Внутри нет ни .NET, ни сборщика мусора. Собственный транслятор **nekoc** (Roslyn) переводит подмножество C# в
C++20, а clang собирает из него обычное freestanding-ядро. C# здесь — язык исходников, а не среда выполнения.

## Что уже умеет

- **Загрузка и железо** — BIOS и UEFI через Limine, до 16 процессоров (SMP), ACPI, APIC-таймер, PCI/PCIe, MSI и MSI-X.
- **[Драйверы](docs/DRIVERS.md)** — подписанные модули `/lib/drivers/*.drv`, загрузка и выгрузка из командной строки ядра, IOCTL из приложений.
- **Память** — свои таблицы страниц с NX и W^X, SMEP/SMAP, buddy-аллокатор, растущая куча ядра, стеки с guard-страницами.
- **Многозадачность** — вытесняющий планировщик с приоритетами, мьютексы и семафоры, обнаружение взаимных блокировок.
- **Программы** — процессы в ring 3 со своими адресными пространствами и потоками, загрузчик ELF, Ctrl+C и `kill`,
  futex, TLS, исключения `try/catch`; падение программы не роняет систему.
- **Файлы** — VFS, initrd, `/dev`, `/proc`, каналы (`a | b`), FAT32 с длинными именами на дисках virtio, SATA и NVMe, чтение ext2/3/4, кэш блоков с отложенной записью.
- **Сеть** — virtio-net, RTL8139C+ и экспериментальная поддержка RTL8168H/8111H. Стек TCP/IP на C# поддерживает DHCP, DNS, ping, UDP, TCP. Внутри есть веб-сервер, который открывается в
  браузере хоста, и `fetch`, который качает страницы из интернета.
- **USB** — контроллер xHCI, хабы, горячее подключение, клавиатура, мышь и флешки (FAT32 монтируется в `/media`).
- **Графика** — рабочий стол `nekowm` с CPU-композитором: окна-процессы, тени, панель задач, меню запуска, терминал,
  монитор системы, часы, Paint, файловый менеджер, общий буфер обмена. Под ним — база для своих DE/WM: `/dev/fb0` и `/dev/input`, общая память, каналы с
  передачей файлов, `poll`, оконный протокол и SDK `Nekotia.Gui` ([docs/GRAPHICS.md](docs/GRAPHICS.md)).
- **Отладка** — экран смерти со стеком вызовов в терминах C# (методы, файлы, строки), отладка по строкам C# в gdb и
  VS Code, 190+ самотестов, которые CI прогоняет в QEMU на BIOS и UEFI.

<div align="center">
<img src="docs/images/shell.png" alt="Shell в ring 3: конвейеры, потоки, DNS, HTTP, файлы, /proc" width="820">
<br><br>
<img src="docs/images/desktop.png" alt="Рабочий стол nekowm: терминал, системный монитор и часы — каждое окно отдельный процесс" width="820">
</div>

## Быстрый старт

Нужны .NET SDK 10, GNU Make 4.3+, clang/lld/llvm, OpenSSL 3 с заголовками для C, xorriso, QEMU и Limine. На Arch Linux всё ставит один скрипт:

```sh
git clone https://github.com/Pawmii/Nekotia.git && cd Nekotia
scripts/setup-arch.sh      # пакеты; на других системах: Limine — scripts/fetch-limine.sh
make doctor                # проверить, всё ли на месте
make run                   # собрать C# → C++ → ядро → ISO и запустить в QEMU
```

При первой сборке Make создаёт пару ключей Ed25519 в `~/.config/nekotia/drivers/`.
Закрытый ключ остаётся на машине сборки. Каждая сборка встраивает открытый ключ в ядро
и подписывает совместимые с ним драйверы. Подробнее в [описании драйверов](docs/DRIVERS.md).

Откроется окно QEMU с командной строкой ядра. Кликните в него и попробуйте:

| | |
|---|---|
| `help`, `info`, `ps`, `lspci`, `lsusb`, `disks` | система и устройства |
| `drivers`, `drivers ioctl stopwatch 0xd010` | список модулей и время с загрузки секундомера в миллисекундах |
| `ifconfig`, `ping 10.0.2.2`, `netstat` | сеть (QEMU раздаёт адрес по DHCP и выпускает в интернет) |
| `cd /mnt`, `write note.txt hi`, `cat note.txt` | `/mnt` — это диск `build/disk.img`, он переживает перезапуск |
| `sh` | shell в ring 3: `ls /bin \| grep s \| wc`, `primes 3000000 4`, `host example.com`, `fetch example.com \| head -n 5` |
| `httpd &` в `sh` | затем откройте **http://localhost:8080/** в браузере хоста |
| `nekowm` | рабочий стол (или сразу `make run-desktop`); Win+E — проводник, Ctrl+Alt+T — терминал, Super — меню |
| `neko` | котик |
| `crash null` | посмотреть на экран смерти |

Alt+Shift переключает раскладку EN/RU, ↑/↓ — история, Tab — дополнение, Ctrl+C — прервать программу.

### Проводная сеть

В QEMU по умолчанию используется virtio-net. Для проверки драйвера Realtek C+ выполните
`make test TEST_NIC=rtl8139 TEST_TIMEOUT=180`. На ПК драйвер рассчитан на RTL8168H/8111H
с PCI ID `10ec:8168` и XID `541`. Другие ревизии с тем же PCI ID могут требовать другой инициализации.

При загрузке система ждёт появления сигнала на кабеле и запрашивает IPv4 по DHCP.
Если сеть не заработала, в консоли ядра выполните `ifconfig`. Если интерфейса нет, проверьте
`lspci` и `dmesg`. При сообщении `link down` проверьте кабель. После подключения выполните `dhcp`.
Команда обновит адрес и DNS-серверы, включая `/etc/resolv.conf` для браузера.
Проверить DNS отдельно от ICMP можно командой `host wikipedia.org`. Команда `ping wikipedia.org 1`
дополнительно проверяет ответ на ICMP, который некоторые сети блокируют.

## Как выглядит код

Программа для ring 3 — обычный C# с `Main`. Make сам находит каталоги в `user/` и кладёт программы в `/bin`:

```csharp
// user/visits/Visits.cs — пример: каталог user/visits с nekotia.json и этим файлом
using Nekotia;
using Nekotia.User;

public static class Program
{
    public static int Main(string[] args)
    {
        Console.WriteLine($"Hello from ring 3! I am process {Process.Id()}, {Time.UptimeMs()} ms after boot.");

        int fd = File.Open("/mnt/visits.txt", File.Write | File.Create | File.Append);
        if (fd < 0)
            return Tool.Fail("visits", fd);
        foreach (string arg in args)
            Console.WriteLine(arg);
        long result = File.WriteText(fd, "one more visit\n");
        File.Close(fd);
        return result < 0 ? Tool.Fail("visits", result) : 0;
    }
}
```

В `args` попадают только аргументы после имени программы. Для двоичных данных можно
передать обычный `byte[]` в `File.ReadBytes` и `File.WriteAll`. Подробнее о [массивах в user mode](docs/LANGUAGE.md#массивы-в-user-mode).

Код ядра — тот же язык. Например, системный вызов, написанный на C#:

```csharp
// kernel/Net/Sockets.neko — `connect` для программ
@syscall(40)
static long TcpConnect(ulong ip, ulong port)
{
    int h = Tcp.Connect((uint)ip, (ushort)port, Process.CurrentPid());
    return h < 0 ? h : Install(KindTcp, h);   // сокет — обычный файловый дескриптор
}
```

Поддерживаются `struct`, `enum`, указатели и `unsafe`, свойства и операторы, generic-методы, function pointers,
паттерны и `switch`-выражения, `try/catch/finally`, интерполяция строк без аллокаций (`$"{size,8:size}"`).
Файлы `.neko` добавляют немного сахара: `defer`, `lock`, `asm { }`, `loop`, `for i in 0..n`. Подробности — в
[docs/LANGUAGE.md](docs/LANGUAGE.md).

## Как это устроено

```
 kernel/*.cs, *.neko         sdk/ (C# API ядра и программ)         user/*/ (программы)
          └───────────────────────────┬──────────────────────────────────┘
                                      ▼
        nekoc (tools/nekoc, Roslyn): .neko → C# → проверка подмножества → C++20 с #line на строки C#
                                      ▼
        clang++ -ffreestanding  +  runtime/ (C++: загрузка, память, прерывания, драйверы, VFS, FAT32)
                                      ▼
        ld.lld → nekotia.elf  +  initrd.tar (/bin, /lib/drivers, /etc)  →  Limine  →  nekotia.iso  →  QEMU / железо
```

В `runtime/` находятся загрузка, таблицы страниц, планировщик, VFS и FAT32. Драйверы PCI из `runtime/src/drivers/`
собираются в отдельные `.drv`. Код платформы из `drivers/platform/` компилируется в `platform.drv`.
В `kernel/` находятся shell, сетевой стек, `/proc` и системные вызовы. Программы пользуются SDK `sdk/Nekotia.User`,
графические — ещё и `sdk/Nekotia.Gui`.
Подробное описание всех подсистем — [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Отладка

<div align="center">
<img src="docs/images/stop.png" alt="Экран смерти: исключение, стек вызовов с C#-методами и строками, регистры" width="820">
</div>

- **Экран смерти** показывает тип исключения в терминах .NET (`NullReferenceException`, `StackOverflowException`…),
  место в C#-файле, стек вызовов и регистры. Проверить все варианты: `crash null|div|throw|assert|pf|gp|ud|stack|nx|wp|deadlock`.
- **Расширение VS Code** (`make vscode-ext`) с language server `nekoc lsp`: автодополнение, подсказки, переход к
  определению — для `[Native]`-методов прямо в C++-рантайм, ссылки, переименование, ошибки nekoc на лету, и всё это
  в `.neko` тоже. Сервер стандартный (LSP по stdio), подключается и к Neovim, Helix, Zed.
- **F5 в VS Code** (или кнопка отладки в статус-баре) — свой отладчик расширения, ничего больше ставить не нужно:
  собирает ядро с `-O0`, запускает QEMU и gdb, останавливается на точках останова прямо в `.cs` и `.neko`. В стеке
  вызовов имена C# (`Commands.Dmesg`), процессоры — это потоки, вывод serial идёт в Debug Console, есть остановка на
  панике ядра и на `throw`. Без VS Code: `make debug` и `gdb build/debug/nekotia.elf -ex 'target remote 127.0.0.1:1234'`.
- **`make run-host`** запускает ядро как обычный Linux-процесс с ASan/UBSan — быстрый прогон самотестов.

## Команды сборки

| Команда | Что делает |
|---|---|
| `make run` / `make run-uefi` | собрать и запустить в QEMU (BIOS / UEFI) с диском, сетью, USB-клавиатурой и планшетом |
| `make run-desktop` | то же, но сразу в рабочий стол `nekowm` (`DESKTOP=имя` — в другой) |
| `make run-desktop FULLSCREEN=1` | на весь экран; в окне macOS картинка тянется вместе с окном, Cmd+F переключает |
| `make run AUDIO=pipewire` | звук (HDA и PC-спикер) через другой бэкенд QEMU (по умолчанию `pa`; `AUDIO=none` — без звука) |
| `make test` | самотесты в QEMU на BIOS и UEFI + проверка FAT32-образа (то же делает CI) |
| `make test-nekoc` | тесты транслятора |
| `make run-host` | ядро как Linux-процесс с санитайзерами |
| `make debug` | отладочная сборка, QEMU ждёт gdb на `:1234` |
| `make drivers` | собрать и подписать модули в `build/drivers/` |
| `make iso`, `make kernel`, `make user`, `make initrd` | отдельные этапы сборки |
| `make check` | только диагностика nekoc |
| `make vscode-ext` | расширение VS Code: language server, подсветка `.neko`, сниппеты, «показать C++ для метода» |
| `make test-lsp` | тесты language server и клиента VS Code |
| `make test-debug` | отладчик VS Code целиком: `make debug` → QEMU → gdb, сеанс по DAP |
| `make doctor`, `make clean` | проверить инструменты, удалить `build/` |

## Структура репозитория

| Каталог | Что там |
|---|---|
| `kernel/` | ядро на C#: shell, сетевой стек (`Net/`), `/proc`, системные вызовы, самотесты |
| `drivers/` | интерфейс модулей, правила сборки, PCI, клавиатура и мышь PS/2, RTC, подключение съёмных носителей |
| `user/` | программы для ring 3: `sh`, `ls`, `cat`, `grep`, `wc`, `httpd`, `fetch`, `nc`, `primes`…; рабочий стол `nekowm` и его приложения `term`, `files`, `sysmon`, `clock`, `paint`, `about`; `notify` — уведомление из shell |
| `sdk/` | C# API: `Nekotia.Sdk` для ядра, `Nekotia.User` для программ, `Nekotia.Gui` — рендер, шрифты, оконный протокол |
| `runtime/` | C++: загрузка, память, планировщик, процессы, драйверы, VFS, FAT32, рантайм программ |
| `tools/nekoc/` | транслятор C# → C++ |
| `tests/nekoc/` | тесты транслятора |
| `editor/vscode-nekotia/` | расширение VS Code |
| `initrd/` | файлы, которые попадают в `/etc` и `/home` системы |
| `docs/` | [архитектура](docs/ARCHITECTURE.md), [язык](docs/LANGUAGE.md), [графика](docs/GRAPHICS.md) |

## Статус

| Фаза | |
|---|---|
| 0–1. Фундамент и транслятор | ✅ загрузка, nekoc с диагностикой, сахар `.neko`, тесты транслятора, CI |
| 2. Прерывания, время, консоль | ✅ APIC, IRQ на C#, консоль с кириллицей, экран смерти, `try/catch` |
| 3. Виртуальная память | ✅ свои таблицы страниц, buddy, растущая куча, глобальные страницы |
| 4. Многозадачность | ✅ потоки, SMP, мьютексы и семафоры, обнаружение deadlock |
| 5. Пользовательский режим | ✅ процессы, ELF, системные вызовы на C#, SMEP/SMAP, futex, TLS |
| 6. Драйверы и файловые системы | ✅ PCI, virtio, AHCI, NVMe, xHCI, VFS, FAT32, `/proc`, каналы, TCP/IP |
| 7. Инструменты разработчика | 🚧 language server ✅, отладка в один клик ✅; дальше — шаблоны, документация SDK |
| 8. Графика | 🚧 база для DE/WM ✅, рабочий стол `nekowm` на CPU ✅; загрузочный экран ✅, звук HDA (`/dev/audio`, `play`, `volume`) ✅, браузер NetSurf через Linux-слой ✅; дальше — драйверы GPU, TrueType |

Подробный план и то, что осталось в каждой фазе, — в [ROADMAP.md](ROADMAP.md).

## Лицензия

Nekotia распространяется под [Nekotia Noncommercial License](LICENSE). Коротко:

- ✅ можно использовать, изучать, изменять и распространять — и исходники, и собранные образы;
- ✅ кто получил от вас сборку, вправе запросить у вас её исходный код, и вы обязаны его предоставить;
- ❌ нельзя использовать в коммерческих целях без отдельного разрешения автора;
- ❌ нельзя выдавать весь проект за свой: сохраняйте указание автора и отмечайте, что версия изменена.

Это некоммерческая лицензия с открытым исходным кодом (source-available): по определению OSI «open source» не
должен ограничивать коммерческое использование. Шрифты Terminus и Rubik (SIL OFL 1.1), заголовок `limine.h` (0BSD) и
загрузчик Limine (BSD-2-Clause) остаются под своими лицензиями.
