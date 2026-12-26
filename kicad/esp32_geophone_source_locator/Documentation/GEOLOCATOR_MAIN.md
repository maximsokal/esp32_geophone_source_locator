# MAIN у корпусі Ambox N11BW

Відкрийте плату в KiCad 10 і натисніть **Alt+3**. Якщо користуєтеся ZIP, розпакуйте весь каталог разом із `3dmodels` і `Libraries/MainFit.pretty`.

| Файл | Призначення |
| --- | --- |
| `3D_Assembly/geolocator_main.kicad_pcb` | Загальний вигляд зі знятою верхньою половиною корпусу. У моделі COVER_MAIN кришку приховано. Вертикальна антена закріплена безпосередньо на нижній платі. |
| `3D_Assembly/main_closed.kicad_pcb` | Закритий корпус, вікна, індикація та доступ до роз’ємів |
| `3D_Assembly/main_layers.kicad_pcb` | Плата реле й носій PB2 винесені праворуч, видно розташування нижніх модулів. Для перевірки висоти використовуйте закриту збірку. |
| `3D_Assembly/geolocator.kicad_pcb` | MAIN і чотири виносні блоки REMOTE |

## Плати для редагування

Шість окремих двошарових плат мають доріжки й металізовані отвори. Їх можна редагувати в PCB Editor. Коренева плата показує мережі всієї системи, включно з чотирма REMOTE. Її повітряні лінії не слід трасувати як одну плату. Збірки для примірки винесені окремо. Перед виготовленням треба перевірити розпінування, струми, нагрівання та механічні допуски.

| Файл | Розмір, мм | Отвори під виводи + кріплення | Комплектація |
| --- | --- | --- | --- |
| `PCB_MAIN/main_analog.kicad_pcb` | 96 × 128 | 179 + 11 | AD7606, чотири AD620, XIAO nRF54L15, TCA9548A, дві гребінки та отвір під антенне гніздо |
| `PCB_MAIN/main_selftest.kicad_pcb` | 80 × 100 | 198 + 8 | Вісім реле A-5W-K, 35 резисторів, два SS8050D, два діоди, чотири конденсатори, чотири гребінки |
| `PCB_MAIN/main_pb2.kicad_pcb` | 50 × 70 | 87 + 4 | PocketBeagle 2 над реле. microSD у нижньому гнізді PB2 |
| `PCB_MAIN/main_control.kicad_pcb` | 122 × 86 | 159 + 4 | Передня вертикальна плата за дисплеєм і клавіатурою. ESP32-S3, Pololu, INA3221, барометр, ADS1015, MCP4725 та C403 |
| `PCB_MAIN/main_ports.kicad_pcb` | 78 × 22,6 | 80 + 4 | Задня горизонтальна плата з блоком J2 на чотири RJ45 |
| `PCB_MAIN/main_signals.kicad_pcb` | 74 × 19 | 32 + 4 | Гребінка JSIG 2×4 з боку дротів. Над J2 дві групи по три індикатори для ESP32 і nRF. R201–R203 для ESP32. R501–R503 для nRF, по 330 Ом як проєктне припущення. |

## Розташування

Система координат у міліметрах. X праворуч, якщо дивитися на дисплей. Y від передньої панелі до задньої. Z від верхньої площини нижньої плати вгору. Усі плати завтовшки 1,6 мм. Верхні поверхні трьох ярусів на висотах 0, 25 та 50 мм. Між ярусами стійки заввишки 23,4 мм. Відстані між осями стійок нижнього ярусу 72 × 92 мм, верхнього 36 × 64 мм. Розміри плат і стійок, крім заданих 80 × 100 мм, є пропозицією для примірки.

Габарити корпусу за [сторінкою Ambox N11BW](https://arduino.ua/prod5788-korpys-plastikovii-dlya-elektroniki-n11bw-110x140x180mm) і [кресленням BOX148](https://arduino.ua/images/BOX148-00.jpg) становлять 140 × 180 × 109,5 мм. У назві товару висоту округлено до 110 мм. У кожній половині є 12 стійок. Для нижньої плати використано шість із них. Внутрішні ребра, вентиляцію, пази, різьбу та кріплення змодельовано спрощено.

Праворуч розміщено UPS з двома елементами 18650 і фільтр. USB-C на задній панелі належить UPS і призначений для живлення й заряджання. USB-C PB2 залишається всередині. Кнопка ввімкнення поряд із J2. Зовнішнього роз’єму антени на корпусі MAIN немає. Штирьова антена nRF така сама, як на REMOTE (`geolocator_remote/Whip.step`). Штир стоїть вертикально всередині корпусу, між ярусами електроніки та фільтром. Блок RJ45 і дві групи індикаторів відцентровані відносно задньої панелі. Осі USB-C, RJ45 і кнопки живлення розташовані на висоті 34,6 мм від верхньої площини нижньої плати.

У моделі ADS1015 займає 28 × 17 мм, MCP4725 займає 16 × 14 мм. Обидва модулі поміщаються на передній платі. Їхні корпуси та контактні ряди орієнтовні. C403 розміщений біля U401. Групи R401, R402, R403 відтворені як 5, 5 і 10 окремих резисторів 34 кОм. Габарит реле взято з [паспорта FCL, с. 6](https://www.fcl-components.com/downloads/MICRO/fcai/relays/a.pdf#page=6). Розміщення гребінок JA та JT запропоновано для оцінки вільного місця. Їхню кількість, нумерацію контактів, орієнтацію модулів і діаметри свердління треба звірити з реальною збіркою.

## Міжплатні з’єднання MAIN

Перший контакт позначений прямокутним майданчиком. Нумерація в таблиці від 1 зліва направо за списком. Ряди під паяння дротів мають різні кроки. Для JR1–JR4 дроти паяють знизу. JSIG має два ряди, непарні контакти в одному ряду, парні в іншому. З’єднувати потрібно за назвами мереж. Наприклад, JA3.7 йде на JT1.1, а JA3.8 на JT1.2.

| Плата | Ряд | Мережі за номером контакту |
| --- | --- | --- |
| analog | JA1 | 1 `AD7606_BUSY`, 2 `AD7606_CONVST`, 3 `AD7606_RESET`, 4 `AD7606_CS`, 5 `AD7606_FRSTDATA`, 6 `AD7606_MISO`, 7 `AD7606_SCLK`, 8 `AD7606_DOUTB`, 9 `GND`, 10 `AD7606_5V`, 11 `GND`, 12 `SYS_5V_SW` |
| analog | JA2 | 1 `TCA0_SCL`, 2 `TCA0_SDA`, 3 `TCA1_SCL`, 4 `TCA1_SDA`, 5 `TCA2_SCL`, 6 `TCA2_SDA`, 7 `TCA3_SCL`, 8 `TCA3_SDA`, 9 `GND`, 10 `I2C_SDA`, 11 `I2C_SCL`, 12 `TCA9548A_RESET` |
| analog | JA3 | 1 `AMP4_P`, 2 `AMP4_N`, 3 `AMP3_P`, 4 `AMP3_N`, 5 `AMP2_P`, 6 `AMP2_N`, 7 `AMP1_P`, 8 `AMP1_N`, 9 `GND`, 10 `ADC_V3`, 11 `ADC_V4`, 12 `ADC_V7`, 13 `ADC_V8` |
| analog | JA4 | 1 `ESP32_5V`, 2 `NRF_RED`, 3 `NRF_YELLOW`, 4 `NRF_GREEN`, 5 `GND`, 6 `SYS_5V_SW`, 7 `+3.3V` |
| selftest | JT1 | 1 `AMP1_P`, 2 `AMP1_N`, 3 `GEO1_P`, 4 `GEO1_N`, 5 `ADC_V3`, 6 `GND` |
| selftest | JT2 | 1 `AMP2_P`, 2 `AMP2_N`, 3 `GEO2_P`, 4 `GEO2_N`, 5 `ADC_V4`, 6 `GND` |
| selftest | JT3 | 1 `AMP3_P`, 2 `AMP3_N`, 3 `GEO3_P`, 4 `GEO3_N`, 5 `ADC_V7`, 6 `GND` |
| selftest | JT4 | 1 `AMP4_P`, 2 `AMP4_N`, 3 `GEO4_P`, 4 `GEO4_N`, 5 `ADC_V8`, 6 `GND` |
| selftest | JT5 | 1 `SYS_5V_SW`, 2 `GND`, 3 `SELFTEST_SEL_AMP`, 4 `SELFTEST_SEL_GEO`, 5 `SELFTEST_POL`, 6 `DAC_OUT` |
| pb2 | JP1 | 1 `ESP32_5V`, 2 `GND`, 3 `PB2_UART0_TX`, 4 `PB2_UART0_RX` |
| pb2 | JP2 | 1 `PB2_UART_ESP_TX`, 2 `PB2_UART_PB_TX`, 3 `AD7606_CONVST`, 4 `AD7606_RESET`, 5 `AD7606_BUSY`, 6 `GND`, 7 `AD7606_MISO`, 8 `AD7606_FRSTDATA`, 9 `AD7606_CS`, 10 `AD7606_SCLK`, 11 `AD7606_DOUTB` |
| control | JC1 | 1 `UPS_5V_OUT`, 2 `GND`, 3 `UPS_5V_AFTER_CH1`, 4 `BUTTON_ON_5V`, 5 `SYS_5V_SW`, 6 `GND`, 7 `FILTER_5V_in`, 8 `GND`, 9 `AD7606_5V`, 10 `GND`, 11 `ESP32_5V`, 12 `GND` |
| control | JC2 | 1 `+3.3V`, 2 `GND`, 3 `KEYPAD_ADC`, 4 `GND`, 5 `+3.3V`, 6 `TFT_CS`, 7 `TFT_RST`, 8 `TFT_DC`, 9 `SPI_MOSI`, 10 `SPI_SCLK` |
| control | JC3 | 1 `SYS_5V_SW`, 2 `GND`, 3 `SELFTEST_SEL_AMP`, 4 `SELFTEST_SEL_GEO`, 5 `SELFTEST_POL`, 6 `DAC_OUT` |
| control | JC4 | 1 `LOGGER_RED`, 2 `LOGGER_YELLOW`, 3 `LOGGER_GREEN`, 4 `GND`, 5 `PB2_UART_ESP_TX`, 6 `PB2_UART_PB_TX`, 7 `GND`, 8 `ESP32_5V`, 9 `GND`, 10 `+3.3V`, 11 `I2C_SDA`, 12 `I2C_SCL`, 13 `TCA9548A_RESET`, 14 `SYS_5V_SW`, 15 `GND` |
| control | JC5 | 1 `ADS_PIN1`, 2 `ADS_PIN2`, 3 `ADS_PIN3`, 4 `ADS_PIN4`, 5 `ADS_PIN5`, 6 `ADS_PIN6`, 7 `ADS_PIN7`, 8 `ADS_PIN8`, 9 `ADS_PIN9`, 10 `ADS_PIN10` |
| control | JC6 | 1 `GPIO1_TEMP_ADC`, 2 `GND` |
| ports | JR1 | 1 `SYS_5V_SW`, 2 `+3.3V`, 3 `GND`, 4 `TCA0_SCL`, 5 `TCA0_SDA`, 6 `GEO1_N`, 7 `GEO1_P` |
| ports | JR2 | 1 `SYS_5V_SW`, 2 `+3.3V`, 3 `GND`, 4 `TCA1_SCL`, 5 `TCA1_SDA`, 6 `GEO2_N`, 7 `GEO2_P` |
| ports | JR3 | 1 `SYS_5V_SW`, 2 `+3.3V`, 3 `GND`, 4 `TCA2_SCL`, 5 `TCA2_SDA`, 6 `GEO3_N`, 7 `GEO3_P` |
| ports | JR4 | 1 `SYS_5V_SW`, 2 `+3.3V`, 3 `GND`, 4 `TCA3_SCL`, 5 `TCA3_SDA`, 6 `GEO4_N`, 7 `GEO4_P` |
| signals | JSIG | 1 `LOGGER_RED`, 2 `GND`, 3 `LOGGER_YELLOW`, 4 `LOGGER_GREEN`, 5 `NRF_RED`, 6 `NRF_YELLOW`, 7 `GND`, 8 `NRF_GREEN` |

### Що звірити з пристроєм

- microSD встановлюється в PB2. Окремий U303 вилучено. Контакт SD_CS дисплея не використовується.
- JC1 під’єднує живлення, фільтр і кнопку. JC2.1–3 ведуть до клавіатури, JC2.4–10 до дисплея. JC3 і JT5 мають відповідати один одному. JC6 виводить GPIO1 і землю для датчика температури.
- ADS1 з’єднано тільки з JC5, контакт у контакт. До вибору конкретного ADS1015 перевірте порядок контактів, VDD, GND, шину I²C, ADDR і канали. У проєкті немає автоматичного живлення ADS1. Для U401 прийнято 1 VCC, 2 GND, 3 SCL, 4 SDA, 5 OUT, 6 GND. Звірте обидва ряди з вашим MCP4725.
- Для Q401 і Q402 прийнято E–B–C, для D401 і D402 анод на 1, катод на 2. Звірте нумерацію контактів реле, розміри AD7606, DAT378, мультиплексора, гребінок PB2 та напрям установлення XIAO. Анод світлодіодів на контакті 2. Полярність індикації MAIN потребує перевірки.
- На MAIN XIAO вивід 14 підключено до ESP32_5V, 13 до GND, 12 вільний. У зведеній платі 34-контактне представлення XIAO показує також нижні контакти модуля. На MAIN встановлюють дві гребінки по 7 контактів, на REMOTE застосовано дротове підключення. Контакт 2 кабелю RJ45 не підключений на боці REMOTE.
- Вхід LD1117 має C8 100 нФ, вихід C9 10 мкФ. Вхідна ємність C16 зі старої схеми та додаткові 0805 не перенесені. Резистори по 5 кОм уже є в U19, шунти по 0,1 Ом входять у U21. На REMOTE залишаються R13 і R15 по 3,3 кОм та R14 на клемах геофона.
- Трасування потребує перевірки падіння напруги під навантаженням, повернення струму та шумів аналогових каналів. Дроти, довжину кабелів і струмове навантаження електрична перевірка KiCad не моделює.

## Кріплення

Плату клавіатури U306 притискають до чотирьох дистанційних втулок завдовжки 11,35 мм. Гвинти M2,5×18 вставляються з лицьового боку панелі, гайки встановлюються з внутрішнього боку плати. У панелі та платі передбачено отвори Ø2,8 мм на прямокутнику 60 × 28 мм із центром X = 0, Z = 15 мм. Розмір гвинтів і діаметр отворів попередні, їх слід звірити з реальною клавіатурою.

## Перевірка й відтворення

Закритий STEP перевірено на перетини між різними об’єктами збірки. Внутрішню будову окремої моделі, монтажний інструмент, допуски, виймання microSD, рух клавіш, кабелі, вигини проводів, тепловий режим і радіозв’язок на приладі ще не перевірено. Перш ніж свердлити корпус, приміряйте реальні панелі й модулі.

У каталозі проєкту є редаговані джерела `Tools/main_layout.py` та `Tools/main_parts.py`. Генератор збірок оновлює моделі й бібліотеки. Шість трасованих плат MAIN він не перезаписує. Потрібні CadQuery 2.8.0 і KiCad CLI 10.0.3. Команди виконуються в каталозі KiCad повного репозиторію.

```powershell
python Tools/main_parts.py all
python Tools/generate_geolocator.py --boards-only
python -B -m unittest discover -s Tools
kicad-cli sch export netlist --format kicadxml -o "$env:TEMP/geolocator.xml" esp32_geophone_source_locator.kicad_sch
python -B Tools/verify_main_pcb.py "$env:TEMP/geolocator.xml"
python -B Tools/verify_compact_pcb.py "$env:TEMP/geolocator.xml"
python -B Tools/verify_electrical_pcb.py --netlist "$env:TEMP/geolocator.xml"
kicad-cli pcb export step --force --user-origin 120x110mm -o main.step 3D_Assembly/main_closed.kicad_pcb
python Tools/verify_geolocator_main.py main.step
```

## Міжплатні сигнали

[Усі плати](../../README.md) · Контакти згруповано за мережею з перевірки verify_main_pcb.py. Спільна мережа визначає електричний зв’язок. Порядок прокладання дротів, переріз і точки розгалуження живлення потребують окремого вибору. Зовнішні підключення з одним кінцем на MAIN перелічено вище.

| Мережа | [analog](../PCB_MAIN/main_analog.kicad_pcb) | [selftest](../PCB_MAIN/main_selftest.kicad_pcb) | [pb2](../PCB_MAIN/main_pb2.kicad_pcb) | [control](../PCB_MAIN/main_control.kicad_pcb) | [ports](../PCB_MAIN/main_ports.kicad_pcb) | [signals](../PCB_MAIN/main_signals.kicad_pcb) |
| --- | --- | --- | --- | --- | --- | --- |
| +3.3V | JA4.7 |  |  | JC2.1, JC2.5, JC4.10 | JR1.2, JR2.2, JR3.2, JR4.2 |  |
| AD7606_5V | JA1.10 |  |  | JC1.9 |  |  |
| AD7606_BUSY | JA1.1 |  | JP2.5 |  |  |  |
| AD7606_CONVST | JA1.2 |  | JP2.3 |  |  |  |
| AD7606_CS | JA1.4 |  | JP2.9 |  |  |  |
| AD7606_DOUTB | JA1.8 |  | JP2.11 |  |  |  |
| AD7606_FRSTDATA | JA1.5 |  | JP2.8 |  |  |  |
| AD7606_MISO | JA1.6 |  | JP2.7 |  |  |  |
| AD7606_RESET | JA1.3 |  | JP2.4 |  |  |  |
| AD7606_SCLK | JA1.7 |  | JP2.10 |  |  |  |
| ADC_V3 | JA3.10 | JT1.5 |  |  |  |  |
| ADC_V4 | JA3.11 | JT2.5 |  |  |  |  |
| ADC_V7 | JA3.12 | JT3.5 |  |  |  |  |
| ADC_V8 | JA3.13 | JT4.5 |  |  |  |  |
| AMP1_N | JA3.8 | JT1.2 |  |  |  |  |
| AMP1_P | JA3.7 | JT1.1 |  |  |  |  |
| AMP2_N | JA3.6 | JT2.2 |  |  |  |  |
| AMP2_P | JA3.5 | JT2.1 |  |  |  |  |
| AMP3_N | JA3.4 | JT3.2 |  |  |  |  |
| AMP3_P | JA3.3 | JT3.1 |  |  |  |  |
| AMP4_N | JA3.2 | JT4.2 |  |  |  |  |
| AMP4_P | JA3.1 | JT4.1 |  |  |  |  |
| DAC_OUT |  | JT5.6 |  | JC3.6 |  |  |
| ESP32_5V | JA4.1 |  | JP1.1 | JC1.11, JC4.8 |  |  |
| GEO1_N |  | JT1.4 |  |  | JR1.6 |  |
| GEO1_P |  | JT1.3 |  |  | JR1.7 |  |
| GEO2_N |  | JT2.4 |  |  | JR2.6 |  |
| GEO2_P |  | JT2.3 |  |  | JR2.7 |  |
| GEO3_N |  | JT3.4 |  |  | JR3.6 |  |
| GEO3_P |  | JT3.3 |  |  | JR3.7 |  |
| GEO4_N |  | JT4.4 |  |  | JR4.6 |  |
| GEO4_P |  | JT4.3 |  |  | JR4.7 |  |
| GND | JA1.9, JA1.11, JA2.9, JA3.9, JA4.5 | JT1.6, JT2.6, JT3.6, JT4.6, JT5.2 | JP1.2, JP2.6 | JC1.2, JC1.6, JC1.8, JC1.10, JC1.12, JC2.2, JC2.4, JC3.2, JC4.4, JC4.7, JC4.9, JC4.15, JC6.2 | JR1.3, JR2.3, JR3.3, JR4.3 | JSIG.2, JSIG.7 |
| I2C_SCL | JA2.11 |  |  | JC4.12 |  |  |
| I2C_SDA | JA2.10 |  |  | JC4.11 |  |  |
| LOGGER_GREEN |  |  |  | JC4.3 |  | JSIG.4 |
| LOGGER_RED |  |  |  | JC4.1 |  | JSIG.1 |
| LOGGER_YELLOW |  |  |  | JC4.2 |  | JSIG.3 |
| NRF_GREEN | JA4.4 |  |  |  |  | JSIG.8 |
| NRF_RED | JA4.2 |  |  |  |  | JSIG.5 |
| NRF_YELLOW | JA4.3 |  |  |  |  | JSIG.6 |
| PB2_UART_ESP_TX |  |  | JP2.1 | JC4.5 |  |  |
| PB2_UART_PB_TX |  |  | JP2.2 | JC4.6 |  |  |
| SELFTEST_POL |  | JT5.5 |  | JC3.5 |  |  |
| SELFTEST_SEL_AMP |  | JT5.3 |  | JC3.3 |  |  |
| SELFTEST_SEL_GEO |  | JT5.4 |  | JC3.4 |  |  |
| SYS_5V_SW | JA1.12, JA4.6 | JT5.1 |  | JC1.5, JC3.1, JC4.14 | JR1.1, JR2.1, JR3.1, JR4.1 |  |
| TCA0_SCL | JA2.1 |  |  |  | JR1.4 |  |
| TCA0_SDA | JA2.2 |  |  |  | JR1.5 |  |
| TCA1_SCL | JA2.3 |  |  |  | JR2.4 |  |
| TCA1_SDA | JA2.4 |  |  |  | JR2.5 |  |
| TCA2_SCL | JA2.5 |  |  |  | JR3.4 |  |
| TCA2_SDA | JA2.6 |  |  |  | JR3.5 |  |
| TCA3_SCL | JA2.7 |  |  |  | JR4.4 |  |
| TCA3_SDA | JA2.8 |  |  |  | JR4.5 |  |
| TCA9548A_RESET | JA2.12 |  |  | JC4.13 |  |  |
