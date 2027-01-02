# Загрузчик трёх Artix. Аппаратная часть Zynq

Первый этап для лабораторного стенда с тремя XC7A35T. Два стандартных IP Vivado 2023.1 дают процессору доступ к DIN, CCLK и общему PROGRAM_B. Тестовый генератор, Capture, HP0, схема HVPS и настройки PS остаются прежними. Код приёма файла по Ethernet и передачи через SPI в этот этап не входит.

## Открытый проект на alx-vivo

На хосте проверьте `git status -sb`, `git branch -vv` и `git submodule status` в `/home/alx/xil_proj/aragatz`. При расхождении истории или изменениях в затрагиваемых файлах остановитесь. Для первого перехода на ветку выполните `git fetch origin` и `git switch --track origin/artix_loader`. Для уже настроенной локальной ветки после перехода на неё выполните `git pull --ff-only origin artix_loader`.

В Vivado в контейнере откройте рабочий проект с четырьмя AXI-устройствами и сделайте активной схему `design_1`. Перед редактированием сохраните свои прежние правки. Блоки вручную заранее добавлять не надо. Команды выполняйте по шагам в Tcl Console.

### 1. Проверка без изменения схемы

```tcl
cd /home/alx/xil_proj/aragatz
source scripts/artix_loader.tcl
artix::check
```

[Скрипт](../scripts/artix_loader.tcl) выводит каталоги проекта и исходников. Сверьте их. Ожидаются `ARTIX CHECK OK`, четыре строки `mapped` и две `free`. Проверьте проект, частоту, подключения и Address Editor при любом расхождении. До выяснения причины не выполняйте следующий шаг.

### 2. Добавление и проверка

```tcl
artix::add
```

Команда повторяет проверку, расширяет `ps7_0_axi_periph` с 4 до 6 выходов и запускает `validate_bd_design`. Ждите `ARTIX BD OK`. В Address Editor в пространстве `processing_system7_0/Data` проверьте шесть окон по 64 КиБ.

| Выход | Ведомый интерфейс | База |
|---|---|---|
| M00_AXI | `camera_capture_bd_0/S_AXI` | `0x40000000` |
| M01_AXI | `camera_test_gen_bd_0/S_AXI` | `0x40010000` |
| M02_AXI | `axi_cathode_ctrl_bd_0/S_AXI` | `0x43C00000` |
| M03_AXI | `hv_hk_bd_0/S_AXI` | `0x43C20000` |
| M04_AXI | `artix_gpio/S_AXI` | `0x41200000` |
| M05_AXI | `artix_spi/AXI_LITE` | `0x41E00000` |

При ошибке после начала правки в памяти могут остаться частичные изменения. Сохраните вывод Tcl и не сохраняйте BD поверх рабочего. Вернитесь к предыдущей сохранённой схеме перед повтором. Для проверки уже добавленных блоков выполните `artix::verify` вместо `artix::add`.

### 3. Назначение выводов и сохранение

```tcl
artix::xdc
```

Ждите `ARTIX XDC OK`. Команда повторно проверяет схему и подключает [artix_loader.xdc](../constraints/artix_loader.xdc) по ссылке в `constrs_1` только для implementation. Повторный запуск использует тот же файл. Проверьте новые порты BD и XDC, вручную сохраните BD и обновите `design_1_wrapper`, если им не управляет Vivado. Интерфейс GPIO должен дать один IOBUF в wrapper.

| Внешний порт BD | Источник | Вывод Zynq | Сигнал |
|---|---|---|---|
| `artix_din` | `artix_spi/io0_o` | V18 | DIN первой Artix |
| `artix_cclk` | `artix_spi/sck_o` | V19 | CCLK всех трёх |
| `artix_program_b` | `artix_gpio/GPIO` | AE18 | Общий PROGRAM_B, в wrapper `artix_program_b_tri_io[0]` |

После синтеза и реализации откройте Implemented Design. Для проверки выводов выполните в той же Tcl Console

```tcl
artix::io
report_io
report_drc
report_timing_summary
```

Ожидаются `ARTIX IO OK`, правильное размещение всех трёх выводов, отсутствие ошибок DRC и нарушений тайминга. Проверьте также предупреждения и пути без временных ограничений. XDC задаёт размещение и стандарт I/O. Запас времени прохождения DIN через две загруженные Artix до третьей платы нужно проверить на стенде.

**До программирования стенда сверьте уровни DIN и CCLK на фактических платах.** Для банка 13 Zynq взяты LVCMOS33 из [старого system.xdc](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.srcs/constrs_1/new/system.xdc#L86-L95). В [pins.xdc Artix](https://github.com/aabcompass/artix_board/blob/ddc58d853b5e32dbeabfd5db6a282f5e90545e2a/project_1.srcs/constrs_1/new/pins.xdc#L271-L274) для DIN указан LVCMOS25. Проверьте VCCO соответствующих банков, допустимые напряжения входов и согласование на платах. При несоответствии остановитесь. Проверка I/O в Vivado этого не определяет.

## Параметры и соединения

- AXI GPIO 2.0, один двунаправленный бит без прерываний. После сброса DATA=0 и TRI=1. Вывод отпущен, высокий уровень задаёт внешняя подтяжка. В будущем драйвере держать DATA по смещению `0x00` равным нулю. Запись 0 в TRI по `0x04` тянет PROGRAM_B вниз, запись 1 отпускает его. Не переносить старую запись DATA=3.
- AXI Quad SPI 3.2, Legacy AXI4-Lite, Standard x1, master, 8 бит, один SS, FIFO 16, делитель 16. XIP, Performance и STARTUP отключены. Mode 0 и MSB first задаст ПО. Выбор SS0 нужен внутри ядра. Наружу SS и MISO не выводятся. Входы `spisel` и `ss_i`, если доступны, получают 1, `io0_i`, `io1_i` и `sck_i` получают 0 от уже имеющихся констант. Работа по опросу, SPI IRQ свободен. `hv_hk_bd_0/intr_out` остаётся на `IRQ_F2P`.
- `FCLK_CLK0` 200 МГц идёт на M04/M05_ACLK, оба `s_axi_aclk` и `ext_spi_clk`. Получаем 12,5 МГц CCLK во время передачи. `proc_sys_reset_0/peripheral_aresetn` подключён к M04/M05_ARESETN и обоим `s_axi_aresetn`. Рабочий `clk_pri` Artix будет добавляться отдельно.
- По схемам PDM-ARTIX-BOARD (лист 9) и PDM-ZYNQ-BOARD (листы 5, 7, 9, 18, 33 и 38) при снятых J1/J2 состояние DONE и INIT_B каждой FPGA недоступно Zynq. LATCH относится к последующему управлению. Для [top_artix.bit](https://github.com/aabcompass/artix_board/blob/ddc58d853b5e32dbeabfd5db6a282f5e90545e2a/project_1.runs/impl_35/top_artix.bit) планируется один общий сброс и три передачи из DDR по примеру [hv_cath](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/telnet_cmd.c#L726-L741). [Сквозное соединение](https://github.com/aabcompass/artix_board/blob/ddc58d853b5e32dbeabfd5db6a282f5e90545e2a/project_1.srcs/sources_1/new/top_artix.vhd#L293) работает после конфигурации. Завершение передачи само по себе не подтверждает запуск плат.

## Воспроизведение с нуля

Для отдельной проверки без открытого проекта в Vivado 2023.1 из корня репозитория с инициализированными подмодулями выполните `source scripts/build_from_git.tcl`. [Сценарий](../scripts/build_from_git.tcl) создаёт новый проект в `build/aragatz_git_check` или в ещё не существующем каталоге `ARAGATZ_BUILD_DIR`. После PS и HVPS он добавляет загрузчик, подключает XDC, сохраняет новый BD и создаёт wrapper. Повторять интерактивное добавление в нём не требуется.
