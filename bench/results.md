{"cpu": "12th Gen Intel(R) Core(TM) i5-1240P", "cpus": 16, "kernel": "6.6.87.2-microsoft-standard-WSL2", "redis": "7.0.15", "date": "2026-12-22", "runs": 5} 

| Scenario | Command | kvserver req/s (range) | p50 / p99 ms | Redis req/s (range) | p50 / p99 ms |
|---|---|--:|--:|--:|--:|
| in memory | PING | 118.8k (117.9-120.2) | 0.21 / 0.43 | 117.6k (117.1-119.9) | 0.21 / 0.50 |
| in memory | SET | 122.5k (66.7-126.3) | 0.21 / 0.51 | 100.0k (69.4-133.0) | 0.24 / 0.77 |
| in memory | GET | 107.3k (68.5-121.1) | 0.22 / 0.72 | 100.6k (71.0-122.9) | 0.23 / 0.69 |
| in memory | INCR | 69.3k (43.9-122.9) | 0.37 / 0.91 | 65.6k (54.6-125.3) | 0.38 / 1.27 |
| in memory, pipeline of 16 | SET | 382.0k (331.8-395.6) | 1.69 / 4.71 | 365.5k (339.4-446.0) | 1.75 / 4.54 |
| in memory, pipeline of 16 | GET | 522.5k (331.8-1094.1) | 1.18 / 2.99 | 457.0k (380.5-561.8) | 1.44 / 3.35 |
| log, fsync everysec | SET | 40.4k (26.8-54.8) | 0.56 / 4.82 | 33.3k (23.3-41.4) | 0.67 / 6.79 |
| log, fsync always | SET | 5.8k (4.9-6.8) | 8.41 / 16.18 | 6.8k (4.7-9.7) | 7.29 / 10.68 |
