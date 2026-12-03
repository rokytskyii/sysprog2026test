# Звіт з лабораторної роботи №4
## Реалізація вимог продукту на FreeRTOS: перехід від super loop до задач ОС і кількісне порівняння підходів

* **Дисципліна:** Системне програмування вбудованих систем
* **Тема проєкту:** Мультирежимний реєстратор інцидентів (Incident Recorder: Black Box)
* **Платформа:** STM32 NUCLEO-F411RE (Форма A — реальне обладнання)
* **Прошивка ЛР4:** `git=997ec21` (FreeRTOS Kernel **V10.3.1**, CMSIS-RTOS v2)
* **Базова лінія ЛР3:** `git=1f0dbc4` — [`docs/baseline-lab4.md`](baseline-lab4.md)

**Виконали студенти Факультету інформатики та обчислювальної техніки, Кафедра обчислювальної техніки:**
* Рокицький Олександр Сергійович (група ІО-33)
* Ясан Віктор Костянтинович (група ІО-34)
* Сухомлін Владислав Вікторович (група ІО-35)
* Тетерук Іванна Володимирівна (група ІО-31)

---

### 1. Мета лабораторної роботи

1. Перенести продукт (FR з PRD) з bare-metal super loop на **FreeRTOS** зі збереженням CLI / `STATS` / `MEM` / `EVT` / `LOAD`.
2. Спроєктувати задачі, пріоритети й IPC під обмеження з реєстру ЛР3.
3. Повторити вимірювання S1–S4 і кількісно порівняти підходи
4. Перевірити гіпотези реєстру обмежень і зробити висновок: який підхід обрати для продукту.

---

### 2. Розподіл обов’язків

| Учасник | Роль ЛР4 | Внесок | Артефакти |
| :--- | :--- | :--- | :--- |
| **Рокицький Олександр** (ІО-33) | Розробка на FreeRTOS | Задачі App, mutex/IPC, capture+yield, EXTI btn, journal guard | `firmware/App/*`, `Platform/*`, `docs/rtos-design.md` |
| **Тетерук Іванна** (ІО-31) | Метрики | Сумісність `perf`/CLI з ЛР3; `TASKSTACK`/`HEAP`; аналіз логу | `perf.c`, `tools/analyze_log.py`, `docs/metrics/lab4/` |
| **Ясан Віктор** (ІО-34) | Тестування на обладнанні | Прогін FreeRTOS на стенді, UART-сесія S1–S4 | `lab4_session.log` → `docs/metrics/lab4/session.log` |
| **Сухомлін Владислав** (ІО-35) | Тестування / звіт | Порівняльна таблиця, гіпотези, звіт | `docs/comparison.md`, `docs/lab4-report.md` |

---

### 3. Схема задач і конфігурація ядра

Повний опис: [`docs/rtos-design.md`](rtos-design.md).

#### 3.1. Задачі (фактичні атрибути в `app_start_tasks`)

| Task | Priority | Stack (B) | Wake / IPC | Обґрунтування PRD |
|---|---|---|---|---|
| `btn` | Realtime | 2048 | EXTI PC13 → thread flags | FR-04 / обмеження #2 — не губити B1 під CAM |
| `imu` | High | 1536 | `osDelay` 10 мс + `i2c_mutex` | FR-01 100 Гц під час довгих операцій |
| `cli` | Normal | 2048 | poll UART | FR-08 |
| `baro` | BelowNormal | 1024 | Delay 1 с + `i2c_mutex` | FR-03 |
| `journal` | BelowNormal | 1536 | flag / FSM + `spi_mutex` | FR-05/06/10, обмеження #3 |
| `led` | Low | 512 | Delay 10 мс | FR-09 |
| `camera` | Low | 1536 | flag від incident | FR-04 кадр; поступається IMU |

```
[EXTI B1] ──► btn (Realtime) ──raise_incident──► camera (Low)
imu (High) ──impact/tilt────────────────────────────┘
camera ──start_journal──► journal (BelowNormal) + spi_mutex
imu / baro ── i2c_mutex ── I²C1
```

#### 3.2. Ядро

| Параметр | Значення | Навіщо |
|---|---|---|
| Версія | FreeRTOS **V10.3.1** (Cube Middleware + CMSIS-RTOS v2) | вимога п. 3 |
| Порт | `GCC/ARM_CM4F` | F411RE + FPU |
| Heap | **heap_4**, `configTOTAL_HEAP_SIZE=15360` | задачі/mutex динамічно |
| Tick | 1000 Гц | 1 мс роздільність Delay |
| Preemption | увімкнено | витіснення camera IMU |
| Mutexes | увімкнено (+ priority inheritance) | I²C / SPI / state |
| Stack overflow hook | `vApplicationStackOverflowHook` | діагностика (див. журнал) |
| Timebase | **SysTick**: `HAL_IncTick` + `xPortSysTickHandler` у `SysTick_Handler` | спільний 1 мс тік HAL і ОС |

Метрики ОС `MEM` друкує `TASKSTACK` (`osThreadGetStackSpace`) і `HEAP free=` (`xPortGetFreeHeapSize`); run-time stats за задачами в прошивці **не знімались** (є `configUSE_TRACE_FACILITY`, окремого idle-hook лічильника немає) — LOAD лишається DWT-% як у ЛР3.

#### 3.3. Capture і витіснення
IRQ вимикаються лише на час одного рядка QQVGA; між рядками — `taskYIELD()`, щоб High-prio `imu` отримав CPU. Це зроблено для зменшення jitter IMU, ціною можливих артефактів кадру.

---

### 4. Статус FR: Lab 3 ↔ Lab 4

| FR | Lab 3 | Lab 4 | Доказ ЛР4 |
|---|---|---|---|
| **FR-01** IMU ≥100 Гц | з обмеженням (jitter до 551 мс) | **краще** (jitter max **12 мс**, missed=2 за сесію) | фінальний `IMU_JITTER` |
| **FR-02** tilt | виконана | виконана | логіка `task_imu` |
| **FR-03** BMP180 1 Гц | виконана | виконана | `baro n=152` |
| **FR-04** старт кадру ≤300 мс | PASS (26.8 мс) | **PASS** (btn→cap max **66 мс**) | EVT |
| **FR-05** журнал | з обмеженням (S4 FAIL) | **виконана** (7/7 OK) | `[FLASH] Journal slot` |
| **FR-06** CRC / verify | з обмеженням | **виконана** (0× FAIL) | лог |
| **FR-07** серво Armed | виконана | виконана | self-test / arm |
| **FR-08** CLI | виконана | виконана | `status` під INCIDENT |
| **FR-09** LED | виконана | виконана | режими IDLE/INCIDENT |
| **FR-10** flash не блокує сенсори | з обмеженням | **краще** (IMU йде під journal) | jitter під S4 |

---

### 5. Методика вимірювань

Ті самі канали, що ЛР3 (п. 6.1 методички ЛР4):

| Канал | Що |
|---|---|
| DWT `STAT` / `IMU_JITTER` / `LOAD` | час задач, джитер, CPU % |
| `EVT t_us=` | wall-time між подіями на МК |
| `MEM` + `TASKSTACK` + `HEAP` | MSP painting + HWM задач + heap ОС |
| Linker | FLASH/RAM |

Сценарії: [`docs/scenarios.md`](scenarios.md). Розмітка фаз сесії: [`docs/metrics/lab4/results.md`](metrics/lab4/results.md).

**Прогін ЛР4:** одна сесія `lab4_session.log` — idle (S1) → 2 інциденти + spam `status` (S2/S3) → 5 швидких циклів reset/incident (S4). Камера `PID=0x76`, `cam=1`.

---

### 6. Результати Lab 4 (зведення)

Повні таблиці: [`docs/metrics/lab4/results.md`](metrics/lab4/results.md).

| Метрика | S1 | S2/S3 | S4 (сесія) |
|---|---|---|---|
| LOAD тип / пік | 18–19 / 21 | 18–19 / **61** | 18–19 / **76** |
| camera max | — | **411 мс** | **515 мс** (n=7) |
| IMU_JITTER max | **9.2 мс** | **9.2 мс** | **12.0 мс** |
| IMU missed | **0** | **0** | **2** |
| btn_latency max | — | **3 µs** | 45.9 мс¹ |
| btn→capture_start | — | — | max **66 мс** |
| flash OK | — | 2/2 | **7/7** |
| HEAP free | 4064 | 4064 | 4064 |

¹ Див. примітку в [`comparison.md`](comparison.md) (debounce vs EXTI path).

#### 6.1. Інтерпретація
* **S1:** idle LOAD≈18 % (близько до ЛР3 17 %); IMU jitter ~9 мс, **missed=0** (у ЛР3 S1 уже було missed=25 через спільний цикл).
* **Під capture:** jitter лишається **~10–12 мс**, а не сотні мс — головний виграш витіснення.
* **Flash:** усі 7 слотів збережено без `Header verify FAIL` (у ЛР3 S4 — 38 % FAIL).
* **Вартість:** RAM +18.8 КБ; LOAD пік 76 % vs 63 %; wall-time кадру майже той самий (GPIO).

#### 6.2. Dual-measure
Camera max: DWT 515 мс ↔ EVT 530 мс (Δ≈15 мс) — узгоджено з ЛР3 (~13 мс).

---

### 7. Порівняння з Lab 3 і перевірка гіпотез

Центральний результат — [`docs/comparison.md`](comparison.md) (п. 7.3–7.4).

Ключові числа:

| | Lab 3 | Lab 4 | |
|---|---|---|---|
| IMU_JITTER max (стрес) | 551 мс | **12 мс** | ÷46 |
| Flash FAIL (S4) | 3/8 | **0/7** | |
| btn→capture_start max | 26.8 мс | 66 мс | обидва ≤300 мс |
| RAM | 17.2 % | **31.5 %** | +ОС |
| FLASH | 9.7 % | 11.9 % | |

Гіпотези #1 (jitter) і #3 (flash FAIL) — **підтверджено**; #2 (кнопка) — **частково** (немає повного L2 mid-CAM у сесії); #4 — архітектурно так; #5 — не стресовано L4.

---

### 8. Пам’ять і вартість ОС (п. 6.3–6.5)

| Ресурс | Lab 4 |
|---|---|
| `.text`+`.data` (FLASH) | 62264 B ≈ **11.9 %** / 512 KiB |
| `.data`+`.bss` (RAM) | 41312 B ≈ **31.5 %** / 128 KiB |
| Кадр `s_frame` | 19200 B (як ЛР3) |
| Heap ОС | 15360 B; free після старту **4064 B** (≈11.3 КБ зайнято TCB/стеками/mutex) |
| Σ стеків 7 задач | 10240 B reserve; HWM used ≈ **3560 B** |
| MSP `_Min_Stack_Size` | 1024 B; used 544 B |

Накладні витрати тіку окремо не вимірювались (немає run-time stats %idle); оцінка «ціни ОС» — різниця RAM/FLASH і +1…2 п.п. idle LOAD.

---

### 9. Сценарії, специфічні для ОС (п. 7.2)

| # | Сценарій | Статус у цій роботі |
|---|---|---|
| 1 | Інверсія пріоритетів (mutex vs semaphore) | **не прогонено** окремо; mutex з inheritance увімкнено |
| 2 | Переповнення стека | **спостережено в розробці:** `btn` 512 B + float `printf` → overflow hook; виправлено стеками 2 KiB (див. журнал #1) |
| 3 | Голодування (busy high-prio) | не навмисно; задачі блокуються на Delay/flags |
| 4 | Вичерпання черги | IPC — flags, не queue; n/a |
| 5 | Вичерпання heap | не зменшували `configTOTAL_HEAP_SIZE` до відмови |
| 6 | Tick 1000 vs 100 | не порівнювалось |

Хронологія витіснення на LA / GPIO-trace (вимога п. 10) у репозиторії **відсутня** — непрямий доказ витіснення: `IMU_JITTER` під capture лишається ~10 мс при `camera` 400–500 мс.

---

### 10. Журнал інженерних проблем (≥5; ≥2 специфічні для ОС)

| # | Симптом | Root cause | Виправлення |
|---|---|---|---|
| 1 | **[ОС]** `[FATAL] stack overflow task=btn` | стек 512 B + `printf` float у Realtime-задачі | стеки btn/cli → 2048 B; overflow hook |
| 2 | **[ОС]** `cam=0` / OV7670 мовчить після Cube regen | `.ioc` PA8=`GPIO_Input`, зник MCO1 16 МГц | PA8=`RCC_MCO_1`; MCO у USER CODE + platform |
| 3 | Cube знову зводить HD\|MCLK як Input | codegen з застарілого pin mode | MX_GPIO лише HD; MCLK окремо AF0_MCO |
| 4 | Flash FAIL у ЛР3 під reset mid-write | спільний FSM без власника SPI | `journal` + `spi_mutex` + deferred reset → 0 FAIL у ЛР4 |
| 5 | IMU jitter сотні мс під CAM (ЛР3) | немає витіснення | yield між рядками + High `imu` → 12 мс |
| 6 | CLI `sim indient` / `STATUS` unknown | typo / регістр команди | продукт приймає `stats`/`status` lower; операторська помилка в лозі |

---

### 11. Висновок: який підхід для продукту?

**Для Incident Recorder обираємо FreeRTOS** — за рядками порівняльної таблиці, де FR критичні під навантаженням:

1. **FR-01 під фото:** jitter ÷46 (551→12 мс) — без ОС недосяжно на GPIO-capture.
2. **FR-05/06 під стресом:** FAIL 38 %→**0 %** завдяки єдиному власнику flash.
3. **FR-04** виконується в обох (66 мс ≪ 300 мс); програш кількох десятків мс на старті — прийнятний.
4. **Ціна:** +18.8 КБ RAM і вищий LOAD-пік — у межах F411 (31 % RAM).

Коли повернутися до super loop: якщо відмовитись від GPIO-capture на користь **DCMI+DMA** (камера не тримає CPU) і немає жорсткої вимоги «IMU 100 Гц під час запису», або якщо бюджет RAM <25 КБ.

Зміна вимог, яка знову змінила б вибір: обов’язковий детермінізм порядку кроків без витіснення + мінімальний footprint (навчальний стенд без RTOS).

---

### 12. Посилання на артефакти

| Артефакт | Шлях |
|---|---|
| Дизайн задач | `docs/rtos-design.md` |
| Порівняння / гіпотези | `docs/comparison.md` |
| Baseline ЛР3 | `docs/baseline-lab4.md` |
| Лог / таблиці ЛР4 | `docs/metrics/lab4/` |
| Логи ЛР3 | `docs/metrics/S1.log`…`S4.log` |
| Аналіз | `tools/analyze_log.py` |
| PRD | `docs/PRD.md` |
| Методичка | `docs/LR4-metodychka.pdf` |
