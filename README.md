# work-agent-mouse-keyboard

Прошивка ESP32-S3 — HID-мост для проекта **VDI AI Control Center**.
Принимает команды от backend (FastAPI) и эмулирует реальную мышь/клавиатуру для
машины VDI через USB OTG (USB HID).

> Бэкенд работает с этим устройством через абстракцию `HidBridge` (см.
> `work-agent-backend/app/services/hid_bridge/`). Поддерживаются два транспорта:
> **HTTP** и **WebSocket**.

---

## 1. Аппаратная часть

* Плата: ESP32-S3 с поддержкой USB OTG (например, ESP32-S3-DevKitC-1).
* Подключение: USB-C к VDI-машине — устройство определяется как составной
  HID-композит «Keyboard + Mouse».
* Питание: либо от хост-машины VDI по USB, либо внешнее 5 В.
* Wi-Fi или Ethernet — для связи с backend.

---

## 2. Конфигурация (NVS / `config.json`)

| Параметр              | Назначение                                             |
| --------------------- | ------------------------------------------------------ |
| `wifi_ssid`           | SSID Wi-Fi сети                                        |
| `wifi_password`       | пароль                                                 |
| `api_token`           | токен авторизации, должен совпадать с `ESP32_API_TOKEN` бэкенда |
| `transport`           | `http` или `ws`                                        |
| `http_port`           | порт HTTP-сервера (по умолчанию `80`)                  |
| `ws_path`             | путь WebSocket-эндпоинта (по умолчанию `/hid`)         |
| `vdi_width`           | разрешение VDI по X (для абсолютных координат мыши)    |
| `vdi_height`          | разрешение VDI по Y                                    |

Бэкенд указывает адрес моста через переменные окружения
`ESP32_BASE_URL`, `ESP32_WS_URL`, `ESP32_API_TOKEN` (см. `.env.example` бэкенда).

---

## 3. Транспорты

### 3.1 HTTP

* `POST /hid/command` — выполнить одну команду.
  * Заголовок `X-Api-Token: <api_token>`.
  * Тело: `HidCommand` (см. § 4).
  * Ответ: `HidResponse` (см. § 5). HTTP 200 при `status="ok"`, иначе 4xx/5xx
    с тем же телом.
* `GET /hid/status` — пинг + статус устройства.
  * Заголовок `X-Api-Token: <api_token>`.
  * Ответ: `{ "ok": true, "uptimeMs": 12345, "queueDepth": 0, "fw": "0.3.0" }`.

### 3.2 WebSocket

* Эндпоинт: `ws://<esp32-host>:81/hid`.
  Авторизация — заголовок `X-Api-Token` при handshake (так работает backend).
* Сообщения — JSON, по одному на фрейм.
  * Клиент → ESP32: `HidCommand` (§ 4).
  * ESP32 → клиент: `HidResponse` (§ 5) — обязательно с тем же `id`,
    что у входящей команды.
  * Дополнительно ESP32 может слать события `{"event":"ready"}`,
    `{"event":"emergency_stop"}` (опционально).

Команды выполняются **строго последовательно**. ESP32 ставит входящие
команды во внутреннюю очередь, но реальная задержка очереди контролируется
бэкендом (`HidCommandQueue`).

---

## 4. Формат команды (`HidCommand`)

```jsonc
{
  "id": "uuid-строка",      // уникальный идентификатор, эхом возвращается в ответе
  "type": "mouse.click",    // см. таблицу ниже
  "payload": { ... },       // зависит от type
  "timeoutMs": 5000          // (опц.) сколько ESP32 ждёт завершения, по умолчанию 5000
}
```

### 4.1 Типы команд

| `type`              | `payload`                                                                                              | Описание                                              |
| ------------------- | ------------------------------------------------------------------------------------------------------ | ----------------------------------------------------- |
| `mouse.move`        | `{ "x": int, "y": int }`                                                                               | Переместить курсор в абсолютную точку VDI.            |
| `mouse.click`       | `{ "x": int, "y": int, "button": "left"\|"right"\|"middle" }`                                          | Кликнуть в точке.                                     |
| `mouse.double_click`| `{ "x": int, "y": int }`                                                                               | Двойной клик ЛКМ.                                     |
| `mouse.drag`        | `{ "fromX": int, "fromY": int, "toX": int, "toY": int, "button": "left"\|"right"\|"middle" }`         | Drag&drop с зажатой кнопкой.                          |
| `mouse.scroll`      | `{ "x": int, "y": int, "deltaX": int, "deltaY": int }`                                                 | Прокрутка колесом в указанной точке (ед. — «тики»).   |
| `keyboard.type`     | `{ "text": "string" }`                                                                                 | Ввести строку посимвольно (UTF-8 → HID-коды).         |
| `keyboard.key`      | `{ "key": "Enter" }`                                                                                   | Нажать одну клавишу (см. § 6).                        |
| `keyboard.hotkey`   | `{ "keys": ["Control","Shift","s"] }`                                                                 | Зажать модификаторы + основную клавишу, затем отпустить. |
| `system.stop`       | `{}`                                                                                                   | Аварийный останов: отпустить все клавиши/кнопки и очистить локальную очередь. |

### 4.2 Координаты мыши

* `x`, `y` — **абсолютные пиксели VDI**, отсчёт от левого верхнего угла.
* Допустимый диапазон: `0 ≤ x < vdi_width`, `0 ≤ y < vdi_height`.
* ESP32 нормализует значение в HID Absolute (0..32767) согласно `vdi_width` /
  `vdi_height` из конфигурации.
* При выходе за пределы — отвечать `status="error"` с `error="out_of_bounds"`.

### 4.3 Скорости / тайминги (по умолчанию)

* Между `move` и `press` внутри клика — 10 мс.
* Между `press` и `release` — 30 мс.
* Двойной клик — интервал 80 мс.
* `keyboard.type` — 15 мс на символ (для надёжного распознавания VDI-стороной).
* Drag — `move(from)` → `press` → плавное движение до `to` за ~120 мс →
  `release`.

Эти значения подобраны под типичные VDI; при необходимости их можно
сделать настраиваемыми через `payload.delays`.

---

## 5. Формат ответа (`HidResponse`)

```jsonc
{
  "id": "uuid-строка",        // тот же, что в команде
  "status": "ok" | "error",
  "durationMs": 42,           // фактическое время выполнения
  "error": "string"            // присутствует только при status="error"
}
```

### 5.1 Коды ошибок (`error`)

| Значение            | Когда                                                       |
| ------------------- | ----------------------------------------------------------- |
| `unauthorized`      | неверный/отсутствующий `X-Api-Token`                         |
| `bad_request`       | невалидный JSON / неизвестный `type` / нет обязательного поля |
| `out_of_bounds`     | координаты вне `vdi_width` × `vdi_height`                   |
| `usb_disconnected`  | хост-USB не виден / VDI отключился                          |
| `timeout`           | команда не успела за `timeoutMs`                             |
| `busy`              | пришла новая команда, пока активна `system.stop`            |
| `internal`          | непредвиденная ошибка прошивки                               |

---

## 6. Соглашение по именам клавиш

Для `keyboard.key` и элементов массива `keyboard.hotkey.keys`:

* **Модификаторы** (case-insensitive): `Control`, `Shift`, `Alt`, `Meta` (Windows / Cmd).
* **Спецклавиши**: `Enter`, `Escape`, `Tab`, `Backspace`, `Delete`, `Space`,
  `Home`, `End`, `PageUp`, `PageDown`, `Insert`,
  `ArrowUp`, `ArrowDown`, `ArrowLeft`, `ArrowRight`,
  `F1`…`F12`,
  `CapsLock`, `NumLock`, `PrintScreen`.
* **Печатные символы**: одна буква/цифра/знак UTF-8 (`a`, `A`, `1`, `/`, `?`).
  ESP32 сам подбирает HID-код + Shift при необходимости.

В `keyboard.hotkey.keys` модификаторы перечисляются **первыми**,
последний элемент — основная клавиша. Пример: `["Control","Shift","Tab"]`.

Для нелатинских раскладок (русская и т.п.) — использовать `keyboard.type`,
а не `keyboard.key`.

---

## 7. Безопасность

* Все запросы должны содержать `X-Api-Token` (HTTP) или `?token=` /
  заголовок при WS-handshake. Без него — `401 unauthorized`.
* Рекомендуется выпускать токен длиной ≥ 32 символа и ротировать его в NVS.
* Работать только в доверенной локальной сети — устройство имеет полный
  контроль над VDI.
* `system.stop` должен отпускать **все** удерживаемые модификаторы и кнопки
  мыши даже если внутреннее состояние «потерялось».

---

## 8. Поведение при потере связи

* Если backend не присылал команд > 30 с (heartbeat) — ESP32 выполняет
  локально `system.stop`, чтобы не оставить зажатыми клавиши.
* При обрыве WS-соединения ESP32 переподключается с экспоненциальным
  бэкоффом (1 → 2 → 5 → 10 с, максимум 10 с) и при первом успехе шлёт
  `{"event":"ready"}`.

---

## 9. Минимальный пример (HTTP)

```http
POST /hid/command HTTP/1.1
Host: 192.168.1.50
X-Api-Token: super-secret
Content-Type: application/json

{
  "id": "8e3d1b2e-…",
  "type": "mouse.click",
  "payload": { "x": 640, "y": 360, "button": "left" }
}
```

```json
{ "id": "8e3d1b2e-…", "status": "ok", "durationMs": 47 }
```

---

## 10. Соответствие бэкенду

* Поля `id`, `type`, `payload` совпадают с `HidCommand` в
  `work-agent-backend/app/services/hid_bridge/base.py`.
* Поля ответа `status`, `durationMs`, `error` совпадают с
  тем, что ожидают `Esp32HttpHidBridge` и `Esp32WebSocketHidBridge`.
* Бэкенд гарантирует, что `id` уникален и стабилен, и записывает его в
  `History` как `commandId`.

---

## 11. Сборка прошивки

Проект реализован как PlatformIO/Arduino-прошивка.

```powershell
cd d:\work-agent\work-agent-mouse-keyboard
pio run
pio run -t upload
pio device monitor
```

Для локальной конфигурации можно передать параметры через `build_flags` в
`platformio.ini`:

```ini
-DWORK_AGENT_WIFI_SSID="your-ssid"
-DWORK_AGENT_WIFI_PASSWORD="your-password"
-DWORK_AGENT_API_TOKEN="same-token-as-backend"
-DWORK_AGENT_VDI_WIDTH=1920
-DWORK_AGENT_VDI_HEIGHT=1080
```

Реализованные файлы:

* `platformio.ini` — конфигурация ESP32-S3 и зависимости.
* `src/main.cpp` — HTTP/WS сервер, авторизация, JSON-протокол, absolute mouse HID,
  keyboard HID, `system.stop`, watchdog отпускания клавиш.

Serial monitor поддерживает команды для локальной проверки без Wi‑Fi:

* `help` — список команд.
* `status` — версия, IP, разрешение VDI, emergency-флаг.
* `testmove` — тестово переместить HID-мышь в центр экрана и затем со смещением.
* `cmd {json}` — выполнить произвольную JSON-команду `HidCommand`.

Текущая прошивка использует штатный `USBHIDMouse` с relative reports — это
оказалось надёжнее для Windows, чем custom absolute HID descriptor. Для команд с
абсолютными VDI-координатами прошивка ведёт внутреннюю позицию курсора:

1. При готовности USB HID выполняет auto-home серией relative reports `(-127,-127)`.
2. Считает текущую позицию равной `(0,0)`.
3. Команды `mouse.move/click/drag/scroll` переводит в быстрые relative-шаги
  максимум по `127 px` на HID report.

Wi‑Fi включён в STA-режиме, `WiFi.setSleep(false)`, HTTP/WS-серверы стартуют
после подключения к сети и автоматически поднимаются после reconnect.
