# Логи прогонів Lab 3 / Lab 4

## Lab 3 (`git=1f0dbc4`)

| Файл | Зміст |
|---|---|
| `S1.log` | Idle / простій (п. 6.1) |
| `S2.log` | Armed + інцидент B1 + повторні натискання (L2) |
| `S3.log` | `sim incident` + spam CLI |
| `S4.log` | Стрес: 8 інцидентів, flash OK/FAIL (п. 6.2) |
| `session.log` | Ранній повний сеанс |
| `results.md` | Зведені таблиці |
| `main_session.sal` | Запис Saleae (опційно) |
| `frame0.*` | Dump кадру |

## Lab 4 (`git=997ec21`)

| Файл | Зміст |
|---|---|
| `lab4/session.log` | Єдина UART-сесія (фази S1–S4) |
| `lab4/results.md` | STATS / EVT / MEM / LOAD |

```bash
python3 tools/analyze_log.py docs/metrics/S4.log
python3 tools/analyze_log.py docs/metrics/lab4/session.log
```

Звіти: `docs/lab3-report.md`, `docs/lab4-report.md`. Порівняння: `docs/comparison.md`.
