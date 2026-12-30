# Прерывания расширителей HVPS

См. [управление EC и изменения в Control 3.15](hvps_power.md).

В Control 3.11 запрос `hvps status` читает память PS. У MCP23S08 чтение GPIO или INTCAP может снять прерывание. Если TCP и обработчик защиты независимо читают один расширитель, первый читатель может забрать событие, которое ожидал второй. Подробности есть в [описании MCP23S08, разделы 1.6.8–1.6.11](https://ww1.microchip.com/downloads/aemDocuments/documents/OTH/ProductDocuments/DataSheets/MCP23008-MCP23S08-Data-Sheet-20001919F.pdf#page=17).

## Как это работает в hv_cath

Разбор относится к [исходникам 69e285e](https://github.com/aabcompass/zynq_board/tree/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src). Номера EC в интерфейсе начинаются с 1, в массиве C с 0. На одном MCP23S08 используются шесть младших битов. В паре младший бит соответствует HVON, старший — HVOK.

1. При [инициализации](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.c#L173-L195) GPINTEN сбрасывается, HVON работает на выход, HVOK на вход. После [импульса включения](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.c#L315-L365) HVON переводится на вход. Это позволяет читать обратную связь после отпускания линии.
2. [HV_turnON_list](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.c#L712-L746) вызывает [HV_setINT](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.c#L369-L418). Для выбранных входов INTCON и DEFVAL задают сравнение с единицей. Низкий уровень вызывает прерывание. Именно эта функция стоит на пути команды включения.

| Код при настройке | HVON | HVOK | Что разрешено в GPINTEN для пары |
|---:|---:|---:|---|
| 0 | 0 | 0 | Ничего |
| 1 | 1 | 0 | Только HVON |
| 2 | 0 | 1 | Ничего. Попадает в первую проверку HVON=0 |
| 3 | 1 | 1 | HVON и HVOK |

При коде 1 рост HVOK сам по себе не подключает контроль HVOK. Кроме того, `HV_turnON_list` устанавливает `hv_working_successful` без проверки возвращённых значений. Эту маску нельзя принимать за подтверждение исправности.

3. [Telnet](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/telnet_cmd.c#L598-L617) вызывает [SetupHVPSIntrSystem](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.c#L862-L902) после включения списка. При первом вызове подключается GIC, приоритет 0xA8, тип 0x3 (положительный фронт). В [platform_zynq.c](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/platform_zynq.c#L235) вызов при старте закомментирован. В конце `HV_turnON_list` уже вызывается `HV_getStatus`. Если прерывание возникло во время включения, чтение GPIO может снять его до подключения обработчика.
4. [HVInterruptHandler](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.c#L592-L639) сначала читает INTF всех трёх микросхем, потом INTCAP всех трёх и затем GPINTEN. Содержимое INTCAP для определения причины дальше не используется. Обработчик маскирует отмеченные INTF линии в GPINTEN, добавляет их в 18-битную маску ожидания, пишет событие в журнал и перезапускает Timer0. Из-за `break` увеличивается счётчик лишь первой установленной позиции **общей** маски ожидания. Это может быть даже более старое событие.
5. [Главный цикл](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/main.c#L371-L384) вызывает [HVInterruptService](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.c#L525-L590). Когда Timer0 остановлен, сервис проверяет ожидающие линии работающих EC. При восстановлении единицы он снова разрешает линию в GPINTEN и обнуляет счётчик попыток. При низком уровне увеличивает число неудачных проверок. Условия отключения EC — строго больше 100 неудачных проверок линии или строго больше 1000 учтённых прерываний линии. [Пороги в hv.h](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.h#L142-L144).
6. [HV_getStatus](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.sdk/lwip_proj/src/hv.c#L800-L830) читает три GPIO напрямую и разбирает девять пар. Помимо подтверждения прерываний есть ещё один риск. Обмен SPI в обработчике может прервать обмен основного цикла через те же регистры данных и START.

### Что показывает диагностика на горе

Для EC7–EC9 используются три пары EXP3. В полученном на горе ответе 3.9 поля `exp3_defval=0x3f` и `exp3_intcon=0x3f` соответствуют сравнению всех шести линий с единицей. При этом `exp3_gpinten=0x00`, поэтому в тот момент все шесть источников были запрещены. В ответе 3.10-wdt при `exp3_iodir=0x2a` все три HVON работали на выход. Нулевые GPIO в этом режиме не проверяют работу защиты при включении.

## Что важно для Aragatz

- [В старом BD](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.srcs/sources_1/bd/design_1/design_1.bd#L2588-L2593) сигнал шёл через `xlconcat_1/In1`. В [Aragatz](../scripts/add_hvps_bd.tcl#L167-L194) он подключён прямо к IRQ_F2P. В новом BSP номер прерывания 61. [RTL](https://github.com/aabcompass/hvps_ctrl/blob/5b5b3e88af85808bfeddc01f000f9f1241c35626/rtl/legacy/hv_hk/hv_hk_v1_0_S00_AXI.vhd#L827-L843) инвертирует исходный INTR для GIC. Регистр `intr_level` читает отфильтрованный, неинвертированный сигнал. Значение 1 соответствует неактивной линии. [Адаптер](../ip_repo/hvps_ctrl/rtl/hv_hk_bd.v#L58-L60) объявляет LEVEL_HIGH. Копировать тип триггера старого GIC без проверки нельзя.
- Timer0 работает от AXI независимо от GTU. В [VHDL](https://github.com/aabcompass/hvps_ctrl/blob/5b5b3e88af85808bfeddc01f000f9f1241c35626/rtl/legacy/hv_hk/hv_hk_v1_0_S00_AXI.vhd#L876-L897) период тика равен [100 тактам](https://github.com/aabcompass/hvps_ctrl/blob/5b5b3e88af85808bfeddc01f000f9f1241c35626/rtl/legacy/hv_hk/hv_hk_v1_0_S00_AXI.vhd#L204). В [старом BD](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.srcs/sources_1/bd/design_1/design_1.bd#L1941) использован FCLK1 с [настройкой 200 МГц](https://github.com/aabcompass/zynq_board/blob/69e285ead136b5f7291b848f3621b2145060ad88/clkFromArt.srcs/sources_1/bd/design_1/design_1.bd#L877), в Aragatz — FCLK0 200 МГц. Расчётный интервал для 10000 тиков равен 5 мс. Комментарий в hv.h указывает 10 мс. Фактическая задержка зависит также от перезапусков общего таймера, обмена SPI и основного цикла. На стенде этот интервал не измерялся.
- Для защиты нужен один владелец SPI. Прерывание должно уведомлять сервис, а сервис должен сохранить флаги, обработать все источники, проверить повторную активность общей линии и опубликовать результат для TCP. Для активного источника с разрешённым GPINTEN простой опрос GPIO небезопасен для учёта событий.

Control 3.11 не переносит включение, отключение, настройку GIC или автоматическую защиту. [Условия чтения GPIO](hvps.md#gpio) остаются прежними. Команда `hvps status` не читает ни GPIO, ни INTCAP и не меняет GPINTEN.
