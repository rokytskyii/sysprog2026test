# Таблиці результатів Lab 4 (FreeRTOS)

Прошивка `git=997ec21`. Сирий лог: [`session.log`](session.log) (копія `lab4_session.log`).  
Сесія — один UART-запис; фази зіставлено зі сценаріями S1–S4 (`docs/scenarios.md`).

## Розмітка фаз у `session.log`

| Фаза | Зміст | Аналог |
|---|---|---|
| **A** | Idle після boot → перший `MEM`/`STATS` | **S1** |
| **B** | 2 інциденти (slots 0–1) + spam `status` у INCIDENT → другий `MEM`/`STATS` | **S2** + елементи **S3** |
| **C** | Швидкі `reset`→інцидент, slots 2–6 → фінальний `MEM`/`STATS` | **S4** |

Окремого чистого S3 (`sim incident` + spam *під час* capture) у сесії немає: було `sim indient` (typo) і spam `status` після flash. Вердикти S3 для CLI — за поведінкою у фазі B.

## STATS (DWT)

| name | S1 (фаза A) n / avg / max (мкс) | S2/S3 (фаза B) | S4 (фаза C, накопичено) |
|---|---|---|---|
| imu | 4112 / 1713 / 19148 | 10821 / 1716 / 19148 | 15127 / 1721 / 19148 |
| baro | 41 / 21622 / 24049 | 108 / 21636 / 32413 | 152 / 21595 / 32413 |
| camera | 0 | 2 / 406988 / **410812** | 7 / 440772 / **515053** |
| journal | 0 | 166 / 998 / 19355 | 581 / 1000 / 19382 |
| loop (=крок imu) | 4115 / 1738 / 19150 | 10826 / 1741 / 19150 | 15131 / 1746 / 19150 |
| btn_latency | 0 | 2 / 3 / **3** | 7 / 12980 / **45856** |
| IMU_JITTER max / missed | **9151** / **0** | **9151** / **0** | **12010** / **2** |

> `STAT name=loop` у ЛР4 ≈ час кроку задачі `imu`, не весь super loop ЛР3.

## EVT latencies (мкс)

Парсинг з урахуванням злитих рядків `flash_write_st[CAM]…`.

| Інтервал | n | min | med | max |
|---|---|---|---|---|
| btn_press → incident | 2 | 44995 | 45428 | **45861** |
| incident → capture_start | 7 | 18038 | 20042 | **40785** |
| capture_start → capture_done | 5 | 412121 | 430681 | **529702** |
| flash_write_start → done | 6 | 406434 | 420410 | **431925** |
| btn_press → capture_start | 2 | 65213 | 65646 | **66080** |

Інцидентів з `Journal slot … saved`: **7 / 7**. `Header verify FAIL`: **0**.

## MEM / LOAD / heap

| | S1 | після S2/S3 | після S4 |
|---|---|---|---|
| MSP STACK used / free | 544 / 480 | 544 / 480 | 544 / 480 |
| HEAP free (з 15360) | 4064 | 4064 | 4064 |
| LOAD тип / пік | 18–19 / 21 | 18–19 / **61** | 18–19 / **76** |

### TASKSTACK free (байти, high-water) після S4

| Task | stack size | free | used (оцінка) |
|---|---|---|---|
| btn | 2048 | 1448 | 600 |
| imu | 1536 | 1008 | 528 |
| cli | 2048 | 1216 | 832 |
| baro | 1024 | 784 | 240 |
| led | 512 | 392 | 120 |
| camera | 1536 | 1076 | 460 |
| journal | 1536 | 756 | 780 |
| **Σ** | **10240** | | **≈3560** |

## Dual-measure (camera)

| | DWT `STAT` max | EVT capture_start→done max | Δ |
|---|---|---|---|
| після 7 кадрів | 515053 мкс | 529702 мкс | ≈15 мс |

## Лінкер (збірка `git=997ec21`)

| | Lab 4 | Lab 3 (`1f0dbc4`) |
|---|---|---|
| FLASH (text+data) | 62264 B ≈ **11.9 %** | 50932 B ≈ 9.7 % |
| RAM (data+bss) | 41312 B ≈ **31.5 %** | 22504 B ≈ 17.2 % |

```bash
python3 tools/analyze_log.py docs/metrics/lab4/session.log
```
