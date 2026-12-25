# Nekotia — Roadmap

Цель: настоящая ОС для x86_64 (QEMU и реальное железо), ядро и системные программы которой пишутся на C#
и транслируются в C++. Всё, что критично к памяти и железу, живёт в C++-базе (`runtime/`) и доступно из C#
через `[Native]`. Каждая фаза заканчивается проверкой в QEMU.

Работы по устройству и читаемости существующего кода собраны в [плане рефакторинга](docs/REFACTORING.md).

Обозначения: `[x]` готово, `[ ]` запланировано, `(*)` — растяжимые цели.

---

## Фаза 0 — Фундамент ✅

**Тулчейн**
- [x] `nekoc`: Roslyn-фронтенд, проверка подмножества C#, генерация C++20 (header + один TU)
- [x] Маппинг: namespace, static class, struct (поля, методы, конструкторы, свойства, операторы), enum (+ битовые операторы),
      указатели, `fixed`-буферы, `stackalloc`, generic-методы → шаблоны, function pointers, `ref/out/in`
- [x] Явные касты там, где правила продвижения целых в C# и C++ расходятся (`uint + int` → `long`)
- [x] `#line` директивы: ошибки clang, `addr2line` и gdb указывают на C#-строки
- [x] Диагностика `NEKO0xxx` с подсказками (классы, foreach, строки, float, try/throw…), вывод в формате MSBuild и JSON
- [x] Сахар `.neko`: `asm { }`, `asm "…"`, `defer`, `unless`, `loop`, `for T i in a..b` / `a..=b`, `@entry @packed @inline @noreturn @native @align`
- [x] Makefile: ELF, ISO (Limine, BIOS + UEFI), QEMU, OVMF, host-режим с ASan/UBSan
- [x] Отладка: `make debug` (`-O0`, gdb-сервер), F5 в VS Code, брейкпоинты по строкам `.cs`/`.neko`
- [x] VS Code: грамматика `.neko`, сниппеты, hover, диагностика при сохранении, команды, переход к сгенерированному C++
- [x] IDE-проекты (`Nekotia.slnx`) с десугарингом `.neko` для IntelliSense в `.cs`

**Ядро**
- [x] Загрузка по протоколу Limine (base revision 3), higher-half, HHDM, карта памяти, framebuffer, cmdline
- [x] COM1 serial, форматированный вывод
- [x] IDT + обработчики 32 исключений с дампом регистров, `cr2`, причиной page fault
- [x] Куча: first-fit free list, split/coalesce, выравнивание 16, магия в заголовках, детект double free, `check()`
- [x] Физический page allocator (стек свободных фреймов)
- [x] `operator new/delete`, `memcpy/memset/memmove/memcmp`, `__init_array`
- [x] Самотесты при загрузке (язык, сахар, куча, страницы)

---

## Фаза 1 — Транспилятор v2 и инфраструктура

- [x] **Тесты nekoc** (`make test-nekoc`, `tests/nekoc`): ожидаемые диагностики по строкам + корректный код, чей C++
      обязан компилироваться; семантику проверяют языковые самотесты ядра (host-режим и QEMU)
- [x] **Тест в QEMU** (`make test`): ядро с `cmdline: test` прогоняет самотесты в BIOS и UEFI и выходит через `isa-debug-exit`
- [ ] Атрибут `[KernelTest]` — тесты, которые nekoc собирает сам, вместо ручного SelfTest
- [x] CI (`.github/workflows/ci.yml`): сборка, тесты nekoc, `make check`, host-тесты, QEMU-тесты на BIOS и UEFI
- [ ] Generic-структуры → шаблоны C++ (`List<T>`, `Span<T>`, `Option<T>`)
- [ ] `Span<T>` / `ReadOnlySpan<T>` как пара (ptr, len) с проверкой границ в debug-сборке; `foreach` по span и диапазонам
- [ ] Массивы фиксированного размера как значения (`InlineArray`) и статические буферы
- [x] Интерполяция строк в `Write/WriteLine` → цепочка `Write*` при компиляции (`{x:X}`, `{n:size}`), без аллокаций
- [x] Интерполяция в буфер (`Nekotia.Text`), `byte*` в дырах (свой `InterpolatedStringHandler`), выравнивание
      `{v,8}`/`{v,-8}`, форматы `:X4`, `:D2`; `neko/fmt.hpp` для ядра и программ
- [x] Индексация и `.Length` константных строк (UTF-16 литерал `u"..."[i]`) — таблицы раскладок
- [x] `volatile`-поля
- [x] `switch`-выражения и паттерны (константы, `null`, `_`, отношения, `and`/`or`/`not`, `when`) — и в `is`, и в `case`
- [ ] Вложенные типы, `readonly struct`, `ref struct`, `in`-параметры как `const&`
- [ ] Статические конструкторы с детерминированным порядком инициализации
- [ ] `asm` с операндами: `asm { mov {cr3Value}, cr3 }` — C#-переменные → ограничения GCC (`"=r"`, `"r"`)
- [x] `[Irq(n)]` / `@irq(n)` — C#-метод как обработчик IRQ, регистрация генерируется (`neko_kernel_init`)
- [ ] Обработчики векторов/исключений из C# (`[Interrupt(vector)]` с доступом к кадру прерывания)
- [ ] `[Section("…")]`, `[Used]`, `[Aligned]` для статических полей
- [ ] Инкрементальная генерация (по файлу на тип) и кэш Roslyn-компиляции
- [ ] Отладка в `-O2`-сборке (сейчас точные брейкпоинты по C#-строкам — только в `make debug`, `-O0`)

## Фаза 2 — Прерывания, время, консоль ✅ (основное)

- [x] Свои GDT + TSS, IST-стеки для double fault, NMI, machine check
- [x] Отключение 8259 PIC, LAPIC + IOAPIC (таблицы ACPI: RSDP → XSDT → MADT, interrupt source overrides)
- [x] Таймер: LAPIC 1 кГц, калибровка по PIT (канал 2), `Time.UptimeMs`, `Time.Sleep`, частота TSC
- [ ] HPET, TSC-deadline, tickless-режим
- [x] IRQ API в C#: `[Irq(n)]`, `Irq.Register(line, &Handler)`, счётчики прерываний
- [x] PS/2 клавиатура на C# (scancode set 1, раскладки EN/RU по Alt+Shift, Caps Lock, Ctrl-коды, стрелки, F1–F12)
- [x] USB HID клавиатура и мышь (фаза 6); PS/2 мышь (фаза 8)
- [x] Текстовая консоль во фреймбуфере: PSF1/PSF2 (Terminus 8×16, кириллица), UTF-8, ANSI-цвета, прокрутка, курсор; `Terminal` в SDK
- [x] Командная строка ядра на C#: история, Tab-дополнение, `info/mem/uptime/sleep/irq/colors/neko/selftest/reboot/shutdown…`
- [ ] Двойная буферизация консоли и быстрая прокрутка (memmove по видеопамяти → теневой буфер)
- [x] Журнал ядра: `Log.Debug/Info/Warn/Error` (с интерполяцией), кольцо 64 КиБ с отметками времени, `loglevel=`,
      `dmesg` (вместе с выводом загрузки), `/proc/log`, команда `loglevel`
- [x] Экран смерти «NEKOTIA HAS STOPPED»: STOP-коды, исключения CPU в терминах .NET, `throw` и `Debug.Assert` с C#-местом,
      стек вызовов с C#-методами и строками (таблица символов вшивается вторым проходом линковки), регистры, R — reboot
- [x] `try/catch/finally`, `throw;`, фильтры `when`, перехват по базовому типу: кадры `setjmp` + список очистки потока
      (`defer`/`lock`/`finally` выполняются при раскрутке), `volatile` для локальных из анализа потоков данных, барьеры
      у функций-обратных вызовов; в программах — через TLS (`set_tls`, FS base)

## Фаза 3 — Виртуальная память ✅ (основное)

- [x] VMM: собственные 4-уровневые таблицы страниц (HHDM большими страницами по 2 МиБ), `map/unmap/protect/translate`,
      NX (EFER.NXE), W^X для ядра (.text RX, .rodata R, .data RW), CR0.WP, framebuffer write-combining через PAT
- [x] MMIO (`map_mmio`, uncached) для LAPIC/IOAPIC/ACPI
- [x] Buddy-аллокатор физической памяти: блоки 4 КиБ…4 МиБ, выровнены по размеру, склеивание соседей; `Pages.AllocContiguous`
- [x] Куча в своём виртуальном диапазоне, растёт по требованию (физические кадры могут быть где угодно)
- [x] Стек ядра с guard-страницей → `StackOverflowException` на экране смерти (сворачивание рекурсии в стеке вызовов)
- [x] Освобождение памяти загрузчика (bootloader-reclaimable) после копирования строк Limine и запуска AP
- [x] Ленивое выделение (demand paging): `alloc` только резервирует, страница появляется при первом касании (#PF в
      ring 3 или в копировании ядра); стек программы 1 МиБ, отображены верхние 16 КиБ; `read()` и `mprotect` в
      нетронутую память дозаполняют её
- [x] SMEP/SMAP (фаза 5)
- [x] Блокировка в buddy-аллокаторе (гонка выхода процесса на одном CPU и `alloc` на другом) + поиск двойного
      освобождения внутри свободных блоков
- [x] Глобальные страницы (CR4.PGE) для верхней половины
- [ ] PCID
- [ ] Slab-аллокатор для объектов фиксированного размера (`Slab<T>`)
- [ ] Обёртки владения в C#: `Box<T>` (+ `defer`), `Rc<T>`, арены
- [ ] (*) Ссылочные классы без GC: `class` → объект с подсчётом ссылок в куче ядра

## Фаза 4 — Многозадачность ✅

- [x] Потоки ядра: свой стек с guard-страницей, переключение контекста на asm, повторное использование стеков
- [x] Вытесняющий планировщик: 3 приоритета, round-robin с квантом 10 мс, idle-поток, учёт CPU-времени
- [x] SpinLock (рекурсивный, с отключением прерываний), Mutex, Semaphore (signal из IRQ); сахар `lock (m) { }` в .neko
- [x] Обнаружение deadlock: повторная блокировка и циклы ожидания → STOP 0xE5 DEADLOCK с цепочкой потоков
- [x] FPU/SSE: включается до C++-кода, сохраняется при каждом прерывании и переключении → `float`/`double`, `Maths`
- [x] Потокобезопасная куча и вывод; клавиатура будит shell через семафор
- [x] SMP: запуск AP через Limine MP (до 16 CPU), per-CPU данные через GS, свои GDT/TSS/LAPIC-таймер на каждом CPU,
      общий планировщик (блокировка держится через переключение контекста), IPI: reschedule, TLB shootdown, NMI-остановка при падении
- [x] Приоритетное наследование в Mutex: владелец (и цепочка до 8 владельцев) работает с приоритетом самого
      срочного ожидающего до `Unlock`; мьютекс достаётся самому срочному ожидающему
- [ ] AVX/XSAVE (сейчас только SSE через fxsave), per-CPU кэши кучи

## Фаза 5 — Userspace ✅ (основное)

- [x] Ring 3, `syscall`/`sysret` (swapgs, свой стек ядра на поток через `TSS.rsp0`/GS), таблица системных вызовов
- [x] `[Syscall(n)]` / `@syscall(n)` — системный вызов на C# в ядре (номера от 32; ввод с клавиатуры для программ — тоже C#, через `/dev/console`)
- [x] Процессы: свои адресные пространства (общая верхняя половина), загрузчик статических ELF64 из VFS (`/bin` в initrd),
      `spawn`, `exit`, `wait`, argc/argv, куча программы (`alloc`), полное освобождение памяти при выходе, сироты → ядру
- [x] Несколько потоков в процессе (`thread_create`/`thread_exit`, `Thread.Start/Join`, `SpinLock`, `Atomic`);
      `exit` или падение любого потока завершает весь процесс
- [x] `kill`, Ctrl+C для программы на переднем плане (консоль переходит к тому, кого ждут в `wait`): прерываются
      бесконечный цикл в ring 3, `sleep`, ожидание клавиатуры и ожидание потомка (`Semaphore.WaitInterruptible`)
- [x] Исключения в ring 3 убивают только процесс (код 128 + вектор), ядро продолжает работу
- [x] SMEP/SMAP (где есть в CPU; QEMU — `-cpu qemu64,+smep,+smap`), доступ к памяти программ только через
      `copy_from_user`/`copy_to_user` с обработкой #PF (ошибка вызова вместо экрана смерти)
- [x] User SDK: nekoc с `"target": "user"` (точка входа `Main`), `runtime/user`, `sdk/Nekotia.User`, IDE-проект `user/`
- [x] Shell в userspace (`sh`) и утилиты `ls`, `ps`, `echo`, `kill`, `primes` (параллельный счёт на всех CPU);
      `init=NAME` в командной строке ядра; в shell ядра — `run`, запуск по имени, `progs`, `kill`, процессы в `ps`
- [x] Файлы в программах: 32 дескриптора на процесс, наследование 0–2 и рабочего каталога, `dup/dup2`; `sh` с `cd`,
      `> >> <` и запуском по пути; утилиты `ls`, `cat`, `mkdir`, `rm`, `mv`
- [x] futex (системные вызовы 32/33): `Thread.Join` и `SpinLock` (теперь мьютекс: спин, затем сон) без опроса
- [x] `unmap`/`protect` (34/35): страницы возвращаются ядру и переиспользуются, права страниц (только чтение и т.п.)
- [x] Сигналы: `sigaction`/`sigsend`/`sigreturn` (69–71), обработчик на стеке программы через трамплин рантайма
      (FPU сохраняет он), доставка на возврате из системного вызова (`iretq`-путь) и из прерывания, сигнал прерывает
      блокирующий вызов; по умолчанию код 128+N (Ctrl+C = SIGINT → 130, SIGPIPE → 141, SIGKILL → 137);
      `kill [-SIG] PID`; разделяемая память — фаза 8 (`shm_create` + `mmap`)
- [ ] Лимиты ресурсов (память, файлы, потоки на процесс)

## Фаза 6 — Драйверы и файловые системы

- [x] PCI/PCIe перечисление: ECAM через ACPI MCFG (или порты 0xCF8), рекурсивный обход мостов, BAR с размерами,
      capabilities; `Pci` в SDK, команда `lspci [-v]`
- [x] virtio-blk (virtio 1.x modern PCI, split virtqueue, 8 запросов параллельно, MSI-X или опрос); слой блочных
      устройств (`Block`, `/dev/vda` с побайтовым доступом, RAM-диски); MSI/MSI-X в рантайме; `disks`, MSI в `irq`
- [x] AHCI (SATA): ATA-диски `sda…` (READ/WRITE DMA EXT, 48-битный LBA, FLUSH), ATAPI `cd0…` только на чтение
      (SCSI READ(10)/READ CAPACITY через PACKET), 8 слотов с DMA-буферами, MSI или опрос, восстановление порта после ошибки
- [x] NVMe: admin-очередь (IDENTIFY контроллера и пространства имён, создание очередей), пара очередей
      ввода-вывода на каждый CPU (Set Features «Number of Queues», свой вектор MSI-X и слоты у каждой), PRP-списки, бит фазы, MSI-X или опрос; `nvme0n1`, секторы 512 и 4096 байт
- [x] VFS: дерево узлов с подсчётом ссылок, ramfs, initrd (ustar-модуль Limine, copy-on-write из модуля),
      `/dev/{console,null,zero}`, рабочие каталоги, системные вызовы 16–29; команды `ls/cd/cat/mkdir/rm/mv/write/df`
- [x] Монтирование ФС в каталоги VFS (`FsOps`: ввод-вывод вне замка VFS, дерево каталогов в памяти)
- [x] FAT32: чтение/запись, длинные имена (UTF-16, кириллица), `mkfs`, `mount`/`umount`/`sync`, автомонтирование
      `vda` в `/mnt`, запись сразу на диск; `scripts/fatcheck.py` — независимая проверка образа в `make test`
- [x] Каналы: `pipe` (буфер 64 КиБ, блокирующие чтение/запись, прерываемые `kill`, EOF, broken pipe → 141),
      конвейеры `a | b | c` в `sh`; утилиты `grep`, `wc`, `head`
- [x] `/proc` на C#: version, uptime, cmdline, cpuinfo, meminfo, processes, threads, mounts, disks, pci,
      net/{dev,arp,tcp,udp} — файлы-генераторы VFS (`Vfs.CreateGenerated`)
- [x] Кэш блоков с отложенной записью: строки 4 КиБ (до 8 МиБ, LRU), чтение пропущенных строк сериями до 64 КиБ,
      поток `block-writeback` (раз в секунду, соседние строки одним запросом), `flush`/`sync_all`, сброс перед
      перезагрузкой/выключением, выброс строк извлечённой флешки; статистика в `/proc/meminfo`
- [x] ext2/ext3/ext4 — чтение: карта блоков до тройной косвенности, extents ext4, 64-битные дескрипторы групп; дерево
      при монтировании, соседние блоки одним запросом; `mount` и автомонтирование флешек выбирают FAT32 или ext;
      самотест на образах ext2 (блок 1 КиБ) и ext4 (`scripts/make-ext-images.sh`)
- [ ] FAT12/16; запись в ext2
- [x] virtio-net (общий virtio-транспорт с virtio-blk) и стек TCP/IP **на C#** (`kernel/Net`): ARP, IPv4, ICMP, UDP,
      DHCP, DNS, TCP (рукопожатие, окна, повторная передача, FIN/RST, TIME_WAIT); сокеты — файловые дескрипторы,
      системные вызовы 40–48 на C# (`@syscall`); `ifconfig`, `ping`, `arp`, `netstat`; программы `httpd`, `fetch`,
      `nc`, `host`; `make run` пробрасывает localhost:8080 → :80
- [x] TCP: оценка RTT (RFC 6298, Карн), контроль перегрузки (slow start, congestion avoidance, fast retransmit/recovery
      NewReno), сборка сегментов не по порядку в кольце + SACK в обе стороны (восстановление нескольких дыр за RTT),
      масштабирование окна и буферы 128 КиБ, ACK до SND.MAX после отката; ICMP «порт недоступен»; самотест: 1 МиБ по
      loopback, теряющему каждый 9-й сегмент (`Stack.LossEvery`), — 1.3 с вместо 29
- [ ] IPv6, TCP timestamps, delayed ACK
- [x] USB: xHCI (передача от BIOS, сброс, кольца команд/событий, scratchpad, MSI-X), перечисление устройств на
      корневых портах, HID boot-клавиатура (→ скан-коды PS/2 для драйвера на C#, автоповтор через SET_IDLE) и мышь; `lsusb`
- [x] USB: хабы USB 2/3 любой глубины (route string, TT, SET_HUB_DEPTH), горячее подключение и извлечение (поток
      `usb-hub`), флешки (Bulk-Only Transport + SCSI, сбросы при stall) → блочные `usbN`, FAT32 монтируется в
      `/media/usbN` и отмонтируется при извлечении; `lsusb` деревом; самотест с хабом и флешкой за ним
- [ ] USB: изохронные устройства (звук), UAS, несколько LUN

## Фаза 7 — Инструменты разработчика

- [x] **Nekotia Language Server** (`nekoc lsp`): десугаринг `.neko` + Roslyn → автодополнение, подсказки, сигнатуры,
      переход к определению (для `[Native]` — в C++), ссылки, переименование между проектами, структура, диагностика
      Roslyn и nekoc на лету прямо в `.neko`; LSP-клиент в расширении без npm; `make test-lsp`
- [x] Семантическая подсветка (модификатор `native` для `[Native]`-вызовов и типов), CodeLens «C++»
- [x] Отладка из VS Code в один клик: свой debug adapter (DAP поверх gdb/MI, без cpptools) — `make debug` + QEMU + gdb,
      точки останова в `.cs`/`.neko` (лямбды nekoc на той же строке не мешают шагам), CPU как потоки, имена и типы C#,
      Locals/Registers, выражения и команды gdb в Debug Console, остановка на панике и на `throw`; `make test-debug`
- [ ] `nekoc new module`, шаблоны проектов, документация SDK (генерация из XML-комментариев)
- [ ] Пакет расширения в Open VSX / Marketplace

## Фаза 8 — Графика и полировка

Подробно — [docs/GRAPHICS.md](docs/GRAPHICS.md).

**База для своих DE/WM (ядро)**
- [x] Дисплеи: `neko::display` — реестр драйверов, `/dev/fbN` (mmap с write-combining, ioctl `INFO`/`PRESENT`, запросы
      драйвера от 0x4480), владелец-писатель ставит консоль на паузу, экран смерти её возвращает; драйвер `bootfb`
- [x] Ввод: `neko::input`, `/dev/input` с захватом (события клавиш с символом по раскладке, движение, кнопки, колесо,
      абсолютные координаты), Ctrl+Alt+Backspace — аварийный выход, Ctrl+Alt+F12 — потоки в serial
- [x] PS/2 мышь на C# (IntelliMouse с колесом), USB-мыши, virtio-input (планшет QEMU); i8042 вычитывается до конца из
      обоих IRQ + сторожевой поток (линии по фронту); состояние кнопок у каждого устройства своё
- [x] Общая память (`shm_create` + `mmap`), каналы сообщений с передачей открытых файлов (`ipc_*`), `poll` по любым fd,
      `mmap`/`ioctl` для устройств (`DeviceOps::open/poll/map/control`), страницы `Shared` в PTE
- [x] Часы реального времени (CMOS RTC, системный вызов 49, `Clock` в SDK), `/proc/stat`, `/proc/display`
- [x] TLB shootdown переписан: запрос под замком, диапазоны, подтверждение из циклов ожидания замков (раньше два CPU,
      снимавшие отображения одновременно, портили запросы друг друга)

**SDK `Nekotia.Gui` и протокол**
- [x] Оконный протокол (окна в общей памяти клиента, Damage/Frame, Configure/Attach, фокус, ввод)
- [x] `Canvas`: сглаженные фигуры, тени, градиенты, блиты с альфой; `Font` (PSF2 + Unicode); `Theme`; `App`/`Window`
- [x] `WindowServer` — серверная половина протокола для любого рабочего стола; `Screen`, `InputDevice`, `Damage`, `Cursor`

**Первый рабочий стол: nekowm (CPU)**
- [x] Композитор по изменённым прямоугольникам, обои, тени, заголовки с кнопками, перетаскивание, изменение размера,
      разворачивание, сворачивание, панель задач, часы, меню запуска, Alt+Tab, Alt+F4, Ctrl+Alt+T; `make run-desktop`
- [x] Приложения: `term` (sh через pipe, ANSI, история), `sysmon`, `clock`, `paint`, `about`
- [x] Двойной буфер дисплея (page flip, драйвер `bochs` для VGA в QEMU, `ioctl` FLIP), vsync-пейсинг кадров
      (`ioctl` VBLANK: из драйвера или программные 60 Гц), профилирование `nekowm -v`; `memcpy`/`memset` по 8 байт и
      non-temporal копирование во фреймбуфер (кадр под TCG: 60 → 4.5 мс); KVM в `make run`, когда он есть
- [x] Двойная буферизация окон (два буфера в общей памяти, `Damage` с номером буфера → `Release`), живое изменение
      размера (по одному `Configure` без ответа), новый буфер уходит вместе с первым кадром
- [x] Буфер обмена (живёт в сервере дисплея: `ClipboardSet/Get/Data` с текстом в общей памяти, `App.SetClipboard/
      GetClipboard`); в терминале выделение мышью, Ctrl+Shift+C/V, средняя кнопка; файловый менеджер `files`
      (папки, предпросмотр текста, запуск программ, удаление, новая папка, копирование файла через путь в буфере)
- [x] Уведомления (`App.Notify`, команда `notify`) и перетаскивание между окнами в протоколе; показывает их `kotatsu`,
      там же обои и настройки из файла
- [ ] То же в `nekowm`

**Дальше**
- [x] virtio-gpu (2D): два ресурса хоста на несмежных страницах, `present` по буферу (`ioctl` 0x4406), flip через
      SET_SCANOUT, консоль выгружается фоновым потоком, экран смерти — `emergency_present`; `make run VGA=virtio`
- [x] Первый модуль NVIDIA (`make nvidia`) — фильтр PCI из RM, проверка версии через `/dev/nvidiactl`
      и контроль целостности прошивок GA10x в QEMU
- [x] Инициализация NVPort, блокировка событий RM, проверка системных буферов и диапазонов DMA
      в QEMU, чтение версии и секций контейнера GSP кодом NVIDIA
- [x] Контрольный срез QEMU BIOS/UEFI: нативный реестр/журнал RM, жизненный цикл MSI на self-IPI,
      read-only BAR отдельного виртуального устройства и подготовка GSP/ucodes в RAM; GPU или VRAM это не проверяет
- [x] Воспроизводимая открытая сборка `vkprobe` с glibc и настоящим Vulkan loader, ELF со строгой проверкой GA106 и readback
- [x] [RTX 3060: ручная проверка](docs/NVIDIA.md#проверка-на-rtx-3060) — на физической карте подтверждены PCI `10de:2504`, BOOT42 GA106 `0x176` и файловая маска прошивок 3; не запуск GSP/3D
- [x] Native private user-page pin: фактические QEMU BIOS/UEFI проверки защиты/fork/unmap/exit/exec, отказ shared mapping и отдельный двухпоточный private VM тест; не GPU DMA/import
- [x] Native FD refs: в BIOS/UEFI проверены same-File reuse, fork, неудачный/успешный exec и CLOEXEC; точный откат не закрывает другой слот. Не выдача capability; транзакции полномочий, полный epoll и GPU mmap остаются отдельными задачами
- [x] Native shared mapping lease: реально пройдены rollback второй страницы, close/fork/failed exec/unmap, независимый буфер по прежнему VA, busy shrink до последней lease, exit/exec и SMP; 12 BIOS/UEFI прогонов без ошибок, не GPU DMA/import
- [x] Возврат защищённых capability root metadata и повторная регистрация vendor children в четырёх NVIDIA-гостях, не выдача полномочий
- [x] Реальная раздельная остановка/перезапуск NVPort, control event, native sink и NvLog/DBG; публичные математические P-384/RSA векторы проверены, не OBJSYS или SPDM-аутентификация
- [x] Изолированный native writable MMIO QEMU testdev: BIOS UC RW NX и 0→1 с teardown, UEFI BME active и отказ без изменения Command; оба 239/0, не BAR/IRQ/DMA RTX
- [x] Обычные непубликованные FD: реальный pipe/Channel/socketpair/AF_UNIX accept/SCM copyout rollback и успешная передача, отдельный commit/abort/fork/exec собственных File; 12 BIOS/UEFI прогонов, не выдача полномочий
- [x] Закреплённый TLS/thread-state: 39 реальных отказов выделения, rollback/retry; официальный P-384 нативный запрос энтропии отклонён в QEMU без оставления ключей, не готовая SPDM-сессия
- [x] Реально проверены 11 NvLog/DBG отказов выделения и startup retry, точный CPU pin/unpin ABI на собственных RW/RO страницах с shared/unmapped отказом, защищённая identity ControlState node; 12 штатных прогонов, без токена/PFN/user grant или DMA
- [x] Native scatter RAM: реальные adjacent owner leases, WB, partial-map rollback и strict PTE/TLB/frame retirement; не VRAM или DMA
- [x] Нативные слабые epoll File-наблюдения: alias/reuse, точный ADD/MOD/DEL, last close, fork/dup, oneshot и реальное уведомление ожидания; 14 BIOS/UEFI прогонов, не полный Linux epoll/GPU event
- [x] Обычные eventfd/timerfd: истинные atomic credits, неблокирующее переполнение, competing reader и rearm/interrupt, включая bounded rearm предельного конечного deadline; реальные 16 BIOS/UEFI прогонов, не GPU events
- [x] Immutable native MCFG vendor size/copy ABI на действительной совместимой Q35 таблице (stock/FW/DMAR шесть гостевых прогонов), не PCI config access или DMA
- [x] Native CPU RAM ниже 4GiB: whole-compound/scatter retirement и реальный mixed Q35 512M low/1024M total, оба BIOS/UEFI d055=2 с usable/free high RAM; штатные low-only d055=1, не DMA или VRAM
- [x] Native AML/I2C/runtime PM/suspend notifier явно недоступны и проверены без операции питания или I2C; обычный poll корректно перепроверяет фактический timer cap и исходный timeout, 18 реальных гостевых прогонов
- [x] Typed per-open VFS poll lifecycle и действительный version-only control File без ложной готовности/epoll; не GPU event
- [x] Реальная Q35 nested PCI ancestor route и отказ unrelated sibling в двух BIOS/UEFI гостях; остальные восемь NVIDIA flat route, только read-only provenance
- [x] Native nonrecycled CPU allocation/map identities на реальных contiguous/scatter leases, независимые kernel views и точный retirement; 20 полных гостевых прогонов, не VRAM/DMA
- [x] Реальный пустой vendor RM file-private: анонимный File, три отказа конструктора/rollback и native VA locks с retirement; typed compound/scatter CPU backing и точная map-frame metadata, не RM client/VRAM/DMA
- [x] Два действительных prepublication coarse timer worker fixtures с retirement; обычная x86 TDISP service absence подтверждена, не RM timer/IRQ, TDI или разрешение устройства
- [x] Независимые digest-verified GSP/UCODES host snapshot handles, pair/partial/absent и точный retirement: 14 NVIDIA-гостей, в том числе четыре отрицательных с масками 2/1; не исполнение GSP
- [x] Исправление lifetime ordinary signal/wait после фактической EGL UEFI ошибки; все 24 полных BIOS/UEFI прогонов с новой обычной timeout/EINTR/credit регрессией прошли, не доказательство всех конкурентных интерливингов
- [x] Actual root-only vendor lifecycles: ограничение TLS ID, global GPU-lock registry 2 и global registry 6 отказов/rollback, RMAPI lock и пустой control-cache cold restart; 14 подписанных гостей в точном порядке и все 24 проверки, не OBJSYS, RM API/GPU lock или клиент
- [x] Реальная private empty resource-server storage: восемь отказов выделения, rollback и cold restart в 14 подписанных NVIDIA-гостях; не global server, RM client или catalogue
- [x] Bounded native UART TX: действительный host same-loop fixture и локальный drain, две точные строки во всех 24 BIOS/UEFI прогонах; не физическое подтверждение приёма данных
- [x] Actual native log startup status и NVPort refcount rollback/retirement, native RM locks wrapper, пустой opLog3 и private typed system memory-export cache; 14 подписанных гостей в точном порядке, все 24 проверки, не глобальный SYS/OBJSYS, export/client/DMA
- [x] Actual private NVOC OBJPFM/CarveoutMgr, пустой OBJGPUMGR и пустой Fabric: три/generated/семь отказов и cold restart в 14 подписанных гостях, все 24 проверки; не full SYS/OBJSYS, GPU discovery/heap, fabric operations или DMA
- [x] Actual named version-only control File с пустой native nvfp storage: independent locks, checked alias/weak watch/last close и настоящая own FD-table EMFILE rollback/fresh open; d058 историчен при живых named owners, все 24 проверки, не RM client/event/GPU auth
- [x] Actual own control File opener relation через dup/fork/failed exec/committed exec и historical PID token, без credentials/authority; 14 подписанных гостей, все 24 native проверки
- [x] Bounded per-open ordinary RAM views: две настоящие независимые memfd, точный page extent/rights, четыре fd all-or-none, shared lifetime при close/fork/unmap, shrink/refusal/regrow; 14 подписанных гостей и все 24 native проверки, не GPU mmap или RM client
- [x] Actual private software adapter tickets: independent holds, abort/stale/foreign refusal, terminal drain и точный последний reclaim; 14 подписанных гостей и все 24 native проверки, не live GPU/IRQ/DMA admission
- [x] Actual authenticated loader receipt и настоящий owned namespace collision -10, cold image/caps rollback и fresh signed re-entry; 14 обычных signed гостей и отдельные два BIOS/UEFI по243/0 (26 native прогонов), не full RM admission
- [x] Actual committed named control File admission: linked Device inaccessible during active load and retired precommit, same Device/actual File opened after exact committed receipt; 14 ordinary signed guests + dedicated rollback2 only successful second callback, all26 tests; no RM client/authority grant
- [x] Actual private native module image storage: strict CPU image retirement и fresh native lease при реальном stopwatch unload/reload, отдельный -10/old native image retirement и fresh signed re-entry; все26 native BIOS/UEFI, не общий callback drain/выгрузка живого NVIDIA или глобальный W^X
- [x] Actual native CPU WorkerJoin: post-switch/unlink retirement consumed once; clock1 и contention16→typed backing16 в каждом из 16 signed гостей, все26 native BIOS/UEFI; не общий callback drain/полный RM или device admission
- [x] Registered CPU memory consumer idle snapshots: actual existing private CPU diagnostics/failed-load parent checks, live/retained/terminal native records under serialized owner, all26 native BIOS/UEFI; не async producer drain, general unload, новый mapping или device grant
- [x] Actual SYS-absent private probe NvLog/thread DB/TLS parent inverse: observed TLS2→1→0, actual ordinary restart1 per signed and negative+retry3 per dedicated, all26 native BIOS/UEFI; не full SYS/async producer drain/общая unload/device admission
- [x] Раздельный raw-аудит: 24 явных source-unit replacements, внешние 209/211/268 минус152 экспортов; global 57 (56 ABI + 1 future gate), runtime extended 59 (56 ABI + 3 gate), per-device 116 (113 ABI + 3 gate, ещё 57 сверх extended). Новый unresolved startup-exclusive gate не выдаёт authority; прежние missing ABI/gates равны; пять новых resolved WorkerJoin imports вместо двух прежних resolved spawn/for_each_thread и два resolved consumer_records_idle imports не сокращают missing ABI. Удаление разрешённого unchecked dup в пользу уже импортированного checked try_dup и добавление разрешённых kernel per_open_ram_fixture, current_load_epoch и published_load_epoch не сокращают missing ABI. Raw-only registry status/early-owned-child и late SYS/RMAPI failure rollback с actual thread/TLS/NvLog observers, `runtime_proved: false`; промежуточные объекты не выполняются
- [ ] Запустить полный RM на карте, обработать настоящий GPU IRQ, подтвердить готовность GSP и проверить буфер в VRAM
- [x] Гостевой glibc 2.36 + Vulkan loader 1.3.239: настоящий клиент достиг `main` и правильно сообщил
      об отсутствии ICD и в BIOS, и в UEFI (не аппаратный Vulkan)
- [x] Приватный комплект для собственной RTX: подписанный Arch ICD 620.73.04, замкнутые статические зависимости и лицензии; без запуска закрытого кода
- [x] Собран тест настоящей графической pipeline: два проверенных SPIR-V шейдера, vkCmdDraw, 18 зелёных и 46 синих RGBA8-пикселей — критерий будущего аппаратного прогона
- [ ] Загрузить настоящий NVIDIA ICD в госте, затем отрисовать и проверить аппаратный Vulkan-треугольник без экрана
- [x] Отдельный QEMU EGL loader-only: настоящий glibc/GLVND 1.5 libglvnd, пустые client extensions, no vendor display/EGL_BAD_PARAMETER и сброс ошибки; BIOS/UEFI 240/0, не OpenGL-контекст или GPU
- [x] Отдельно собран реальный OpenGL/EGL pbuffer-клиент с PCI/Vulkan/EGL UUID-сопоставлением, настоящими GLSL и точным readback; проверен приватный комплект, не GPU-запуск
- [x] Реальный native App/WindowServer -> приватная копия shm -> Linux vkcompose: BIOS/UEFI 240/0, два перекрывающихся окна, 192 overlap пикселя; собран настоящий Vulkan compute/readback, пока не исполнен на RTX
- [ ] Вывести GPU-буфер в окно, перенести композицию `nekowm` и управление дисплеем на GPU, подтвердить EGL/OpenGL
- [ ] Драйверы GPU в `neko::display` (`bochs` с page flip ✅, virtio-gpu ✅): ускоренные (nvidia …) — `ioctl` от 0x4480,
      второй бэкенд композитора (окна как текстуры)
- [x] Сглаженный текст: `SmoothFont` и заранее отрисованный Rubik (`scripts/bake-font.py`)
- [x] Сглаженный шрифт внутри приложений
- [x] Программы из отдельных репозиториев: клон в `user/NAME`, файлы из его `root/` попадают в initrd
- [ ] Шрифты TrueType: растеризатор в самой системе (сейчас сглаженный шрифт рисуется при сборке)
- [x] Загрузочный экран (`neko::splash`: ночное небо, кот, прогресс по шагам загрузки, затухание в консоль с
      журналом; `nosplash`) и PC-спикер (`neko::speaker`: мелодия на экране смерти, `beep` в оболочке; `nosound`;
      в QEMU — `-machine pcspk-audiodev`, `make run AUDIO=…`)
- [x] Звук через HDA (`drivers/hda.cpp`: CORB/RIRB, поиск пути пин → ЦАП в кодеке, кольцо DMA 64 КиБ;
      `core/audio.cpp`: программный микшер до 4 программ + синтезатор, общая громкость, `/dev/audio`; `play`,
      `volume`; мелодия экрана смерти идёт через HDA, без устройства — через спикер)
- [x] Слой совместимости с Linux (`core/linux.cpp`, docs/LINUX.md): статические бинарники musl/glibc запускаются
      как есть — файлы, память, потоки, сокеты, время; порты в `ports/` (musl, curl + Mbed TLS) и браузер
      NetSurf в окне `nekowm`
- [ ] Linux-слой: fork/execve, обработчики сигналов, AF_UNIX, epoll, динамическая линковка
- [ ] Звук: запись (микрофон), прерывания вместо опроса, громкость в `nekowm`, форматы кроме 48 кГц
- [ ] (*) ACPI-выключение/перезагрузка

---

### Принципы

1. **Железо и память — в C++, логика — в C#.** Новый примитив сначала появляется в `runtime/`, потом получает
   C#-обёртку в SDK через `[Native]`.
2. **Ошибка трансляции — ошибка компиляции.** Неподдерживаемая конструкция даёт `NEKO`-диагностику с подсказкой,
   а не неправильный C++.
3. **Семантика C# сохраняется**: продвижение целых, порядок `defer`, обнуление `stackalloc` и полей структур.
4. **Всё проверяется в QEMU** — host-режим только ускоряет цикл разработки.
