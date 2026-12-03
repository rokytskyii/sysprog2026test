# FreeRTOS design (Lab 4) — код проти обмежень super loop

Прошивка: FreeRTOS V10.3.1 + CMSIS-RTOS v2, tick 1 кГц, heap_4 **15 360 B**.
Продукт і CLI (`STATS` / `MEM` / `EVT` / `LOAD`) сумісні з ЛР3.
Вимірювання / порівняння: [`docs/metrics/lab4/`](metrics/lab4/), [`docs/comparison.md`](comparison.md), [`docs/lab4-report.md`](lab4-report.md).

## Задачі та пріоритети

| Task | Priority | Stack (байти) | Wake / IPC |
|---|---|---|---|
| `btn` | Realtime | 2048 | EXTI PC13 → `osThreadFlags` |
| `imu` | High | 1536 | `osDelay` 10 мс + `i2c_mutex` |
| `cli` | Normal | 2048 | poll UART 5 мс |
| `baro` | BelowNormal | 1024 | Delay 1 с + `i2c_mutex` |
| `journal` | BelowNormal | 1536 | flag / FSM + `spi_mutex` |
| `led` | Low | 512 | Delay 10 мс |
| `camera` | Low | 1536 | flag від incident |

Спільний стан: `state_mutex`. Кадр `s_frame` — static `.bss` (не з heap).

```mermaid
flowchart LR
  EXTI[EXTI_B1] --> btn
  btn -->|raise_incident| cam[camera]
  imu -->|impact_tilt| cam
  cam -->|start_journal| jrn[journal]
  imu --> i2c[i2c_mutex]
  baro --> i2c
  jrn --> spi[spi_mutex]
```

## Як закриваються обмеження ЛР3

| # | Обмеження ЛР3 | Рішення в коді | Очікуваний ефект (гіпотеза) |
|---|---|---|---|
| 1 | Capture блокує IMU (~0.5 с jitter) | IRQ off **лише на рядок**; між рядками `taskYIELD()`; IMU High | `IMU_JITTER` під S3 ↓ на порядок (floor ≈ рядок + schedule) |
| 2 | Кнопка «німа» під CAM | EXTI + Realtime `btn`; EVT навіть якщо incident ігнорується | `btn_press` під час capture; latency ≪ 300 мс |
| 3 | Flash FAIL при reset mid-write | `journal` єдиний власник SPI; `reset` deferred | FAIL rate → ~0 у S4 |
| 4 | Жорсткий `app_run_step` | Окремі задачі / DelayUntil | нова задача без правки чужого циклу |
| 5 | Спільний I²C | `i2c_mutex` навколо MPU/BMP | IMU не ріже mid-transfer baro |

## Плюси / мінуси (якісна оцінка до вимірів)

**Плюси**
- Витіснення довгого capture / erase опитування високопріоритетним IMU.
- Події кнопки не залежать від того, чи крутиться camera в суперциклі.
- Серіалізація flash зменшує гонки `Header verify FAIL`.
- Вимірювання ЛР3 збережені; `MEM` додає `TASKSTACK` / `HEAP` без ламання старих рядків.

**Мінуси / ціна ОС**
- RAM: FLASH≈11.9 %, RAM≈31.5 % (стеки + heap 15 KiB) vs ЛР3 ~17 % RAM.
- Складніший HardFault / пріоритетні інверсії на mutex.
- Yield між рядками може дати артефакти кадру (свідомо прийнято для гіпотези #1).
- `STAT name=loop` тепер ≈ час кроку IMU-задачі, не весь super loop.

## Файли

- [`firmware/App/Src/app.c`](../firmware/App/Src/app.c) — задачі, mutex, incident IPC  
- [`firmware/Platform/Src/platform_stm32.c`](../firmware/Platform/Src/platform_stm32.c) — capture + yield  
- [`firmware/Core/Src/main.c`](../firmware/Core/Src/main.c) / [`freertos.c`](../firmware/Core/Src/freertos.c) — старт  
- [`firmware/Core/Src/stm32f4xx_it.c`](../firmware/Core/Src/stm32f4xx_it.c) — EXTI B1  

Базова лінія: [`docs/baseline-lab4.md`](baseline-lab4.md). Прогін ЛР4: [`docs/metrics/lab4/session.log`](metrics/lab4/session.log).
