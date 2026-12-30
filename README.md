# Aragatz FPGA Project

**Control 3.12 автоматически [инициализирует все три расширителя HVPS](docs/hvps_init.md) при каждом запуске ELF с совместимой PL.** Перед загрузкой на приборе независимо отключите высокое напряжение. Проверяйте `hvps_init` в ответе `info`.

[Control 3.12 с таймером запуска — сборка, стенд и восстановление по TFTP](ps_sw/control/README.md#boot-wdt)

[HVPS — сборка Vivado и диагностика по Ethernet в Control 3.12](docs/hvps.md)

[Память DDR в Control 3.1 — адреса, очередь, STOP, восстановление и метки времени](docs/ddr.md)

[Aragatz Control v3, кольцевые очереди DDR, выдача научных файлов по протоколу v2 и UDP](ps_sw/control/README.md)

[Выгрузка завершённого захвата по PS Ethernet, запуск echo и измерение скорости](ps_sw/lwip_capture/README.md)

[Аппаратная регрессия](ps_sw/baremetal/README.md)
