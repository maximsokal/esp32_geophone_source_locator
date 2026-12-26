# KiCad · локатор джерела сигналу

Відкрийте [єдиний проєкт KiCad 10](esp32_geophone_source_locator/esp32_geophone_source_locator.kicad_pro). Кнопка PCB Editor відкриває електричне розміщення всієї системи. Це зведена плата з мережами без трасування. Для монтажу відкривайте окремі плати MAIN і REMOTE. Для перегляду збірки відкрийте потрібну плату з дерева проєкту й натисніть **Alt+3**.

| Файл | Що показує |
| --- | --- |
| [geolocator](esp32_geophone_source_locator/geolocator.kicad_pcb) | MAIN і чотири REMOTE |
| [geolocator_main](esp32_geophone_source_locator/geolocator_main.kicad_pcb) | MAIN без кришки, вертикальна штирьова антена на нижній платі |
| [main_closed](esp32_geophone_source_locator/main_closed.kicad_pcb) | Закритий корпус, передня та задня панелі |
| [main_layers](esp32_geophone_source_locator/main_layers.kicad_pcb) | Яруси MAIN окремо |
| [geolocator_remote](esp32_geophone_source_locator/geolocator_remote.kicad_pcb) | Один виносний блок |

Шість трасованих плат MAIN і таблицю міжплатних з’єднань описано в [GEOLOCATOR_MAIN](esp32_geophone_source_locator/GEOLOCATOR_MAIN.md). Дві трасовані плати REMOTE наведено в [GEOLOCATOR_REMOTE](esp32_geophone_source_locator/GEOLOCATOR_REMOTE.md). Перед виготовленням потрібна перевірка посадкових місць на реальних модулях.

Усі дочірні аркуші відкриваються з кореневої схеми. Папка `validation` містить вхідні дані для перевірки заміни модулів та каталогу моделей. Файли `.in` не є робочими платами чи аркушами. У `XIAO_Series_SCH_Symbols` зберігається бібліотека Seeed, на яку посилається таблиця символів. Папкою `.history` керує KiCad.
