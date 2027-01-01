# kernel-module-ads1256

IIO-драйвер ядра Linux для АЦП Texas Instruments **ADS1256** и **ADS1255**
(24 бита, до 30 kSPS, SPI) и device tree overlay для платы
**Waveshare High-Precision AD/DA** на Raspberry Pi.

Статус: прототип. Собирается без предупреждений (W=1, sparse) под ядра
Raspberry Pi 6.12 и 6.18, overlay накладывается на дерево Pi 4. На железе ещё
не проверялся.

## Что умеет

- Каналы: `in_voltage0_raw` … `in_voltage7_raw` (AINx относительно AINCOM)
  и дифференциальные пары `in_voltage0-voltage1_raw`, `2-3`, `4-5`, `6-7`.
  У ADS1255 только AIN0, AIN1 и пара 0-1.
- `in_voltage_scale` (мВ на отсчёт) выбирает PGA 1…64,
  список в `in_voltage_scale_available`. Опора 2,5 В, если в DT нет `vref-supply`.
- `sampling_frequency` — скорость данных АЦП, 2,5…30000 SPS, список в
  `sampling_frequency_available`.
- Буфер (`/dev/iio:deviceN`) по собственному триггеру DRDY `ads1256-devN`:
  s32 на канал (24 значащих бита, порядок байт процессора) и метка времени
  s64 в наносекундах, снятая в обработчике прерывания DRDY.
- После смены PGA или скорости драйвер запускает самокалибровку (SELFCAL).
- В простое АЦП в STANDBY, DRDY молчит.
- `debugfs`: `/sys/kernel/debug/iio/iio:deviceN/direct_reg_access` для регистров.

### Один канал и несколько каналов

- **Один канал в буфере**: АЦП преобразует непрерывно, каждый DRDY — один
  отсчёт на заданной скорости.
- **Несколько каналов**: драйвер перебирает мультиплексор, как в разделе
  datasheet «Cycling through the inputs» (после каждого DRDY — WREG MUX, SYNC,
  WAKEUP, RDATA). Общая скорость переключения заметно ниже скорости данных,
  см. таблицу 14 datasheet (при 30 kSPS около 4,4 kHz на все каналы вместе, то
  есть примерно 1,46 kHz на канал для трёх осей, минус задержки драйвера).
  Каналы снимаются по очереди, не одновременно: для трёх осей геофона задержка
  между осями равна периоду переключения.

### Ограничения прототипа

- Частота кварца считается равной 7,68 МГц (как на всех известных платах):
  от неё зависят задержки t6/t11 и максимальная частота SPI 1,92 МГц.
- Каждый отсчёт читается отдельной SPI-транзакцией из потока ядра. На Pi 4
  ожидаю устойчивую работу в буфере примерно до 2–7,5 kSPS. Если отсчёт не
  успевает прочитаться до следующего DRDY (чтение поверх обновления даёт мусор),
  драйвер его отбрасывает. Отброшенные и пропущенные отсчёты одного канала
  считаются в `/sys/kernel/debug/iio/iio:deviceN/dropped_samples` и видны по
  разрывам в метках времени. Буфер с одним каналом на 30 kSPS драйвер не
  запускает (ошибка EINVAL): на чтение остаётся ~3 мкс, нужен режим RDATAC,
  его пока нет.
- Вывод SYNC/PDWN на плате Waveshare драйвер не трогает (на схеме он, судя
  по старому коду, подтянут к питанию). Если на вашей плате он идёт на GPIO
  без подтяжки, добавьте в overlay `powerdown-gpios`.
- Калибровочные регистры OFC/FSC, цифровые GPIO и системная калибровка не
  выведены в sysfs (доступны через debugfs).

## Сборка

На самом Raspberry Pi (Raspberry Pi OS, нужны заголовки ядра):

```sh
sudo apt install linux-headers-rpi-v8 device-tree-compiler   # Pi 4, 64 бит (Pi 5: linux-headers-rpi-2712)
make
make dtbo
```

Кросс-сборка (ARCH/CROSS_COMPILE как для ядра). Нужно полностью собранное
дерево того же ядра, что стоит на Pi, или хотя бы его `Module.symvers`: ядра
Pi собраны с `CONFIG_MODVERSIONS`, и модуль, собранный по дереву после одного
`make modules_prepare`, не загрузится (CI так делает только для проверки
компиляции):

```sh
make KERNEL_SRC=/path/to/linux ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
```

В Yocto рецепт `ads1256-mod` из `meta-geophone` собирает этот репозиторий через
`module.bbclass`; модуль называется `ads1256.ko`. Рецепт сейчас закреплён на
старом коммите с заготовкой и патчем под неё: чтобы взять этот драйвер, нужно
поднять `SRCREV`, удалить патч и добавить установку overlay.

## Подключение Waveshare AD/DA

Плата ставится на разъём Pi, пины (по схеме Waveshare и по старому `adc-reader`):

| Сигнал        | GPIO | Примечание                        |
|---------------|------|-----------------------------------|
| ADS1256 CS    | 22   | spi0 cs0 через `cs-gpios`         |
| DAC8532 CS    | 23   | spi0 cs1, остаётся `/dev/spidev0.1` |
| ADS1256 DRDY  | 17   | прерывание по спаду               |
| ADS1256 RESET | 18   | активный низкий                   |

```sh
sudo cp overlays/ads1256-waveshare.dtbo /boot/firmware/overlays/
echo 'dtoverlay=ads1256-waveshare' | sudo tee -a /boot/firmware/config.txt
sudo reboot
# после перезагрузки
sudo make modules_install && sudo depmod -a
sudo modprobe ads1256        # подтянет industrialio и triggered-buffer
dmesg | grep -i ads1256
```

Параметры overlay: `speed=<Гц>`, `drdy_pin=<gpio>`, `reset_pin=<gpio>`,
`buffer` (включить входной буфер АЦП). Пример:
`dtoverlay=ads1256-waveshare,buffer`.

Overlay отключает `spidev0.0` и переносит выбор кристалла с GPIO8/GPIO7 на
GPIO22/GPIO23. Программы, которые работают с АЦП напрямую через
`/dev/spidev0.0` или библиотеку bcm2835 (старый `adc-reader`), с ним
запускать нельзя.

## Быстрая проверка

```sh
D=$(grep -l ads1256 /sys/bus/iio/devices/iio:device*/name | xargs dirname)
cat $D/in_voltage_scale_available $D/sampling_frequency_available
echo 100 | sudo tee $D/sampling_frequency
cat $D/in_voltage0-voltage1_raw $D/in_voltage_scale   # мВ = raw * scale

# 10 секунд пары AIN0-AIN1 на 1000 SPS в CSV (только стандартная библиотека Python)
sudo tools/ads1256-capture.py --channels voltage0-voltage1 --rate 1000 --seconds 10 > geophone.csv
```

Выгрузка: `rmmod` скажет «in use», пока устройство привязано к драйверу
(триггер по умолчанию держит ссылку на модуль). Сначала отвяжите его:
`echo spi0.0 | sudo tee /sys/bus/spi/drivers/ads1256/unbind`, потом
`sudo rmmod ads1256`.

То же через утилиты ядра: `iio_generic_buffer -n ads1256 -t ads1256-dev0 -c 100 -a`.

## Файлы

- `source/ads1256.c` — драйвер.
- `overlays/ads1256-waveshare.dts` — overlay для Waveshare AD/DA.
- `bindings/ti,ads1256.yaml` — описание DT-биндинга (для будущей отправки в ядро).
- `tools/ads1256-capture.py` — запись буфера в CSV.

Лицензия GPL-2.0 (см. `LICENSE`).
