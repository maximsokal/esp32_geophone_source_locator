# KiCad · локатор джерела сигналу

**Основна нижня плата MAIN з доріжками — [main_analog.kicad_pcb](esp32_geophone_source_locator/PCB_MAIN/main_analog.kicad_pcb).** Стан проєкту — прототип. До замовлення залишаються [перевірки MAIN](esp32_geophone_source_locator/Documentation/GEOLOCATOR_MAIN.md#що-звірити-з-пристроєм) та [REMOTE](esp32_geophone_source_locator/Documentation/GEOLOCATOR_REMOTE.md). Зокрема ADS1015 виведено на JC5 без призначення живлення та шини.

## Дерево проєкту

| Папка | Що відкривати |
| --- | --- |
| PCB_MAIN та PCB_REMOTE | Шість плат головного блока і дві плати виносного блока |
| 3D_Assembly | П’ять складальних видів для Alt+3 |
| Schematics | Дев’ять дочірніх аркушів, доступних із кореневої схеми |
| Libraries та 3dmodels | Спільні бібліотеки та моделі. Локальні fp-lib-table дають змогу запускати DRC для окремих плат |
| Documentation | [Самоперевірка геофона](esp32_geophone_source_locator/Documentation/geophone_selftest.pdf), монтаж, таблиці контактів і перелік деталей |
| Tools | Генератори, тести та вхідні дані. Архівні описи моделей у validation не створюють застарілі STEP |
| Manufacturing | [Стан підготовки до виготовлення](esp32_geophone_source_locator/Manufacturing/README.md) |

## Плати з міддю

Відкрийте потрібний файл у дереві [єдиного проєкту KiCad 10](esp32_geophone_source_locator/esp32_geophone_source_locator.kicad_pro). Для перевірки доріжок увімкніть F.Cu і B.Cu. На зображенні верхній шар червоний, нижній синій. Масштаби різні.

![Доріжки восьми плат](boards.png)

| Файл | Призначення | Сегменти | Перехідні отвори |
| --- | --- | ---: | ---: |
| [main_analog](esp32_geophone_source_locator/PCB_MAIN/main_analog.kicad_pcb) | MAIN · AD7606, AD620, nRF | 680 | 13 |
| [main_selftest](esp32_geophone_source_locator/PCB_MAIN/main_selftest.kicad_pcb) | MAIN · калібрування, реле | 821 | 20 |
| [main_pb2](esp32_geophone_source_locator/PCB_MAIN/main_pb2.kicad_pcb) | MAIN · носій PocketBeagle 2 | 83 | 0 |
| [main_control](esp32_geophone_source_locator/PCB_MAIN/main_control.kicad_pcb) | MAIN · ESP32 і передня панель | 562 | 19 |
| [main_ports](esp32_geophone_source_locator/PCB_MAIN/main_ports.kicad_pcb) | MAIN · чотири RJ45 | 237 | 0 |
| [main_signals](esp32_geophone_source_locator/PCB_MAIN/main_signals.kicad_pcb) | MAIN · індикатори | 112 | 0 |
| [remote_compact_main](esp32_geophone_source_locator/PCB_REMOTE/remote_compact_main.kicad_pcb) | REMOTE · нижня плата з вирізом | 228 | 0 |
| [remote_compact_indicator](esp32_geophone_source_locator/PCB_REMOTE/remote_compact_indicator.kicad_pcb) | REMOTE · індикатори над RJ45 | 51 | 1 |

## Як пов’язані плати

Кнопка **PCB Editor** відкриває зведену плату esp32_geophone_source_locator для звірки з кореневою схемою. Вона охоплює різні корпуси та джгути. Її 335 нерозведених з’єднань не можна замінювати доріжками через межі плат. Оновлення зі схеми (F8) стосується зведеної плати. Окремі файли PCB не успадковують зміни автоматично.

[Карта з’єднань MAIN за сигналами](esp32_geophone_source_locator/Documentation/GEOLOCATOR_MAIN.md#міжплатні-сигнали) показує контакти з обох кінців. Для REMOTE з’єднайте JL1 з JL2 за однаковими номерами 1–5 згідно з [таблицею джгута](esp32_geophone_source_locator/Documentation/GEOLOCATOR_REMOTE.md).

## Збірки для перегляду

Натисніть **Alt+3**. У площині креслення видно копії доріжок відповідних плат. Решта ярусів та вертикальні плати показані об’ємними моделями. Редагуйте мідь у восьми вихідних файлах вище. Після змін оновіть збірки командою `python Tools/generate_geolocator.py --boards-only` у каталозі проєкту з CadQuery 2.8. Збірки не призначені для експорту Gerber.

| Файл | Що показує |
| --- | --- |
| [geolocator](esp32_geophone_source_locator/3D_Assembly/geolocator.kicad_pcb) | MAIN і чотири REMOTE |
| [geolocator_main](esp32_geophone_source_locator/3D_Assembly/geolocator_main.kicad_pcb) | MAIN без кришки, вертикальна штирьова антена на нижній платі |
| [main_closed](esp32_geophone_source_locator/3D_Assembly/main_closed.kicad_pcb) | Закритий корпус, передня та задня панелі |
| [main_layers](esp32_geophone_source_locator/3D_Assembly/main_layers.kicad_pcb) | Яруси MAIN окремо |
| [geolocator_remote](esp32_geophone_source_locator/3D_Assembly/geolocator_remote.kicad_pcb) | Один виносний блок |

Шість трасованих плат MAIN і таблицю міжплатних з’єднань описано в [GEOLOCATOR_MAIN](esp32_geophone_source_locator/Documentation/GEOLOCATOR_MAIN.md). Дві трасовані плати REMOTE наведено в [GEOLOCATOR_REMOTE](esp32_geophone_source_locator/Documentation/GEOLOCATOR_REMOTE.md). Перед виготовленням потрібна перевірка посадкових місць на реальних модулях.

Усі дочірні аркуші відкриваються з кореневої схеми. Папка `Tools/validation` містить вхідні дані для перевірки заміни модулів та каталогу моделей. Файли `.in` не є робочими платами чи аркушами. У `Libraries/XIAO_Series_SCH_Symbols` зберігається бібліотека Seeed, на яку посилається таблиця символів. Папкою `.history` керує KiCad.
