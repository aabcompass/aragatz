# Aragatz FPGA Project

[Команды HV для оператора loz](docs/hvps_loz.txt)

**Control 3.16 автоматически [инициализирует все три расширителя HVPS](docs/hvps_init.md) при каждом запуске ELF с совместимой PL.** Перед загрузкой на приборе независимо отключите высокое напряжение. После `hvps_init=ok` укажите подключённые EC командой [hvps init](docs/hvps_power.md#wiring). На loz выполняйте `./host/aragatz hvps init --ec 7,8,9` при независимо отключённом HV после каждой загрузки. Список хранится в ОЗУ.

В обычной сборке и сборке с WDT доступны [запись кодов ЦАП](docs/hvps.md#dac) и [ручное управление катодами](docs/hvps.md#cathode) через TCP/5002. Доступны [управление питанием EC и защита по прерываниям](docs/hvps_power.md). При загрузке прошивка не задаёт коды и не включает EC.

[Control 3.16 с таймером запуска — сборка, стенд и восстановление по TFTP](ps_sw/control/README.md#boot-wdt)

[HVPS — сборка Vivado, диагностика и управление ЦАП и катодами по Ethernet в Control 3.16](docs/hvps.md)

[Память DDR в Control 3.1 — адреса, очередь, STOP, восстановление и метки времени](docs/ddr.md)

[Aragatz Control v3, кольцевые очереди DDR, выдача научных файлов по протоколу v2 и UDP](ps_sw/control/README.md)

[Выгрузка завершённого захвата по PS Ethernet, запуск echo и измерение скорости](ps_sw/lwip_capture/README.md)

[Аппаратная регрессия](ps_sw/baremetal/README.md)
