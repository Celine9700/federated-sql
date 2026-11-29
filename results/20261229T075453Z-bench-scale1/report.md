# Held-out comparison

Synthetic data, local PostgreSQL, SIMULATED link delay. Generated from `runs.csv` only.

Runs checked against the independent reference: 780. Differences: 0.
Worst selection error of the frozen planner: 277.3% (stale-stats-reversal).

Median milliseconds. Ratios are policy median / fastest fixed median; below 1 beats every fixed plan.

| workload | A | B | C | fastest fixed | static choice | static | adaptive | static ratio | adaptive ratio | selection error | switches | adaptive plans |
|---|---:|---:|---:|---|---|---:|---:|---:|---:|---:|---:|---|
| base | 127.5 | 187.6 | 142.5 | A | CC | 141.7 | 142.6 | 1.112 | 1.119 | 11.8% | 0 | CC CC CC CC CC CC CC CC |
| sel-1pct | 125.5 | 73.4 | 32.7 | C | CC | 34.0 | 33.5 | 1.040 | 1.024 | 0.0% | 0 | CC CC CC CC CC CC CC CC |
| sel-90pct | 176.9 | 718.4 | 711.0 | A | AA | 183.4 | 179.5 | 1.036 | 1.014 | 0.0% | 0 | AA AA AA AA AA AA AA AA |
| skew | 163.9 | 273.9 | 206.4 | A | CC | 190.1 | 187.5 | 1.160 | 1.144 | 25.9% | 0 | CC CC CC CC CC CC CC CC |
| high-delay | 515.0 | 397.4 | 326.6 | C | CC | 324.7 | 325.5 | 0.994 | 0.996 | 0.0% | 0 | CC CC CC CC CC CC CC CC |
| density-reversal | 177.0 | 199.9 | 136.8 | C | CC | 138.2 | 138.5 | 1.010 | 1.012 | 0.0% | 0 | CC CC CC CC CC CC CC CC |
| selectivity-reversal | 146.6 | 223.3 | 168.1 | A | CC | 171.0 | 172.5 | 1.166 | 1.176 | 14.6% | 0 | CC CC CC CC CC CC CC CC |
| 1m | 805.4 | 365.8 | 219.3 | C | CC | 211.8 | 197.9 | 0.966 | 0.902 | 0.0% | 0 | CC CC CC CC CC CC CC CC |
| 90pct-high-reversal | 517.1 | 972.8 | 755.0 | A | AA | 522.2 | 495.2 | 1.010 | 0.958 | 0.0% | 1 | AA AA AA AA AA CC CC CC |
| 90pct-high-control | 520.0 | 962.7 | 791.2 | A | AA | 532.6 | 522.7 | 1.024 | 1.005 | 0.0% | 0 | AA AA AA AA AA AA AA AA |
| 1m-90pct-skew-high-reversal | 2943.4 | 2701.0 | 882.2 | C | CC | 1050.6 | 1067.0 | 1.191 | 1.209 | 0.0% | 0 | CC CC CC CC CC CC CC CC |
| 1m-90pct-skew-high-control | 2898.8 | 2554.0 | 808.6 | C | CC | 886.0 | 897.2 | 1.096 | 1.110 | 0.0% | 0 | CC CC CC CC CC CC CC CC |
| stale-stats-reversal | 2879.5 | 2527.9 | 763.1 | C | AA | 2864.7 | 787.7 | 3.754 | 1.032 | 277.3% | 1 | AA CC CC CC CC CC CC CC |

## Losses above 2%

Difference from the fastest fixed plan, split by median component (ms).

| workload | policy | total | movement | execution | planning + switching | cause |
|---|---|---:|---:|---:|---:|---|
| base | static | +14.3 | -10.7 | +24.9 | +0.0 | estimation (chose another plan), paid mostly in execution |
| base | adaptive | +15.1 | -10.5 | +25.6 | +0.0 | estimation (chose another plan), paid mostly in execution |
| sel-1pct | static | +1.3 | -0.2 | +1.5 | +0.0 | same plan as the fastest: run-to-run variation and overhead |
| sel-1pct | adaptive | +0.8 | -0.1 | +0.9 | +0.0 | same plan as the fastest: run-to-run variation and overhead |
| sel-90pct | static | +6.4 | -0.1 | +6.6 | +0.0 | same plan as the fastest: run-to-run variation and overhead |
| skew | static | +26.3 | -10.4 | +36.6 | +0.0 | estimation (chose another plan), paid mostly in execution |
| skew | adaptive | +23.7 | -10.3 | +33.9 | +0.1 | estimation (chose another plan), paid mostly in execution |
| selectivity-reversal | static | +24.4 | -10.3 | +34.7 | +0.0 | estimation (chose another plan), paid mostly in execution |
| selectivity-reversal | adaptive | +25.8 | -10.3 | +36.1 | +0.1 | estimation (chose another plan), paid mostly in execution |
| 90pct-high-control | static | +12.6 | +0.4 | +12.2 | +0.0 | same plan as the fastest: run-to-run variation and overhead |
| 1m-90pct-skew-high-reversal | static | +168.4 | +0.2 | +168.2 | +0.0 | same plan as the fastest: run-to-run variation and overhead |
| 1m-90pct-skew-high-reversal | adaptive | +184.8 | -0.1 | +184.8 | +0.1 | same plan as the fastest: run-to-run variation and overhead |
| 1m-90pct-skew-high-control | static | +77.4 | +0.5 | +76.9 | +0.0 | same plan as the fastest: run-to-run variation and overhead |
| 1m-90pct-skew-high-control | adaptive | +88.6 | +0.1 | +88.4 | +0.1 | same plan as the fastest: run-to-run variation and overhead |
| stale-stats-reversal | static | +2101.6 | +2221.3 | -119.7 | +0.0 | estimation (chose another plan), paid mostly in movement |
| stale-stats-reversal | adaptive | +24.5 | +39.6 | -21.6 | +6.5 | estimation (chose another plan), paid mostly in movement |

## Detail

p95 comes from few samples and is provisional.

| workload | policy | n | median ms | p95 ms | link ms (simulated) | planning + switching ms | socket bytes | tracked peak MiB | process peak MiB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| base | A | 10 | 127.5 | 160.4 | 18.0 | 0.00 | 4896245 | 1.8 | 186 |
| base | B | 10 | 187.6 | 211.6 | 9.4 | 0.00 | 1475226 | 1.4 | 183 |
| base | C | 10 | 142.5 | 148.1 | 7.4 | 0.00 | 726736 | 0.9 | 183 |
| base | static | 10 | 141.7 | 157.0 | 7.3 | 0.01 | 726736 | 0.9 | 179 |
| base | adaptive | 10 | 142.6 | 152.4 | 7.5 | 0.04 | 726736 | 0.9 | 173 |
| sel-1pct | A | 10 | 125.5 | 163.0 | 17.5 | 0.00 | 4894761 | 1.8 | 189 |
| sel-1pct | B | 10 | 73.4 | 100.5 | 5.6 | 0.00 | 79112 | 0.8 | 188 |
| sel-1pct | C | 10 | 32.7 | 43.7 | 5.6 | 0.00 | 56525 | 0.8 | 183 |
| sel-1pct | static | 10 | 34.0 | 42.2 | 5.4 | 0.01 | 56525 | 0.8 | 180 |
| sel-1pct | adaptive | 10 | 33.5 | 39.6 | 5.5 | 0.04 | 56525 | 0.8 | 177 |
| sel-90pct | A | 10 | 176.9 | 198.6 | 17.7 | 0.00 | 4900963 | 1.8 | 203 |
| sel-90pct | B | 10 | 718.4 | 888.5 | 21.5 | 0.00 | 6587826 | 1.8 | 202 |
| sel-90pct | C | 10 | 711.0 | 856.7 | 13.3 | 0.00 | 3191264 | 1.3 | 198 |
| sel-90pct | static | 10 | 183.4 | 235.3 | 17.5 | 0.01 | 4900963 | 1.8 | 197 |
| sel-90pct | adaptive | 10 | 179.5 | 219.2 | 17.6 | 0.05 | 4900963 | 1.8 | 200 |
| skew | A | 10 | 163.9 | 242.8 | 17.6 | 0.00 | 4896021 | 1.8 | 200 |
| skew | B | 10 | 273.9 | 372.0 | 9.2 | 0.00 | 1472376 | 1.4 | 199 |
| skew | C | 10 | 206.4 | 290.2 | 7.4 | 0.00 | 726736 | 0.9 | 196 |
| skew | static | 10 | 190.1 | 249.9 | 7.3 | 0.01 | 726736 | 0.9 | 193 |
| skew | adaptive | 10 | 187.5 | 292.7 | 7.3 | 0.06 | 726736 | 0.9 | 188 |
| high-delay | A | 10 | 515.0 | 589.2 | 401.9 | 0.00 | 4896245 | 1.8 | 204 |
| high-delay | B | 10 | 397.4 | 514.2 | 235.8 | 0.00 | 1475226 | 1.4 | 203 |
| high-delay | C | 10 | 326.6 | 393.4 | 199.8 | 0.00 | 726736 | 0.9 | 199 |
| high-delay | static | 10 | 324.7 | 414.5 | 200.1 | 0.01 | 726736 | 0.9 | 192 |
| high-delay | adaptive | 10 | 325.5 | 425.8 | 199.9 | 0.06 | 726736 | 0.9 | 191 |
| density-reversal | A | 10 | 177.0 | 214.0 | 17.6 | 0.00 | 4896036 | 1.8 | 206 |
| density-reversal | B | 10 | 199.9 | 263.7 | 9.2 | 0.00 | 1476358 | 1.4 | 204 |
| density-reversal | C | 10 | 136.8 | 178.6 | 7.3 | 0.00 | 726606 | 0.9 | 202 |
| density-reversal | static | 10 | 138.2 | 167.4 | 7.3 | 0.01 | 726606 | 0.9 | 197 |
| density-reversal | adaptive | 10 | 138.5 | 167.8 | 7.3 | 0.06 | 726606 | 1.4 | 195 |
| selectivity-reversal | A | 10 | 146.6 | 180.5 | 17.6 | 0.00 | 4898254 | 1.8 | 208 |
| selectivity-reversal | B | 10 | 223.3 | 244.6 | 11.9 | 0.00 | 2613554 | 1.4 | 205 |
| selectivity-reversal | C | 10 | 168.1 | 195.4 | 7.3 | 0.00 | 727006 | 0.9 | 203 |
| selectivity-reversal | static | 10 | 171.0 | 196.3 | 7.3 | 0.01 | 727006 | 0.9 | 199 |
| selectivity-reversal | adaptive | 10 | 172.5 | 192.5 | 7.2 | 0.05 | 727006 | 0.9 | 195 |
| 1m | A | 10 | 805.4 | 996.4 | 124.6 | 0.00 | 48903021 | 8.8 | 224 |
| 1m | B | 10 | 365.8 | 474.0 | 25.8 | 0.00 | 8293696 | 1.9 | 224 |
| 1m | C | 10 | 219.3 | 309.6 | 7.4 | 0.00 | 727372 | 0.9 | 218 |
| 1m | static | 10 | 211.8 | 295.9 | 7.4 | 0.01 | 727372 | 0.9 | 207 |
| 1m | adaptive | 10 | 197.9 | 296.6 | 7.3 | 0.06 | 727372 | 0.9 | 203 |
| 90pct-high-reversal | A | 10 | 517.1 | 617.9 | 402.3 | 0.00 | 4900845 | 1.8 | 221 |
| 90pct-high-reversal | B | 10 | 972.8 | 1230.7 | 486.1 | 0.00 | 6591064 | 2.3 | 220 |
| 90pct-high-reversal | C | 10 | 755.0 | 893.6 | 320.1 | 0.00 | 3190977 | 1.3 | 220 |
| 90pct-high-reversal | static | 10 | 522.2 | 557.5 | 402.9 | 0.01 | 4900845 | 1.8 | 223 |
| 90pct-high-reversal | adaptive | 10 | 495.2 | 634.7 | 300.1 | 5.63 | 2791538 | 1.8 | 222 |
| 90pct-high-control | A | 10 | 520.0 | 541.0 | 402.9 | 0.00 | 4900963 | 1.8 | 225 |
| 90pct-high-control | B | 10 | 962.7 | 1102.7 | 485.5 | 0.00 | 6587826 | 1.8 | 224 |
| 90pct-high-control | C | 10 | 791.2 | 941.8 | 320.3 | 0.00 | 3191264 | 1.3 | 220 |
| 90pct-high-control | static | 10 | 532.6 | 562.8 | 403.3 | 0.01 | 4900963 | 1.8 | 223 |
| 90pct-high-control | adaptive | 10 | 522.7 | 556.2 | 402.4 | 0.03 | 4900963 | 1.8 | 224 |
| 1m-90pct-skew-high-reversal | A | 10 | 2943.4 | 3036.2 | 2540.7 | 0.00 | 48950475 | 12.8 | 242 |
| 1m-90pct-skew-high-reversal | B | 10 | 2701.0 | 2873.7 | 1979.2 | 0.00 | 37342846 | 9.9 | 239 |
| 1m-90pct-skew-high-reversal | C | 10 | 882.2 | 1107.8 | 320.0 | 0.00 | 3191610 | 1.3 | 235 |
| 1m-90pct-skew-high-reversal | static | 10 | 1050.6 | 1280.8 | 320.1 | 0.01 | 3191610 | 1.3 | 230 |
| 1m-90pct-skew-high-reversal | adaptive | 10 | 1067.0 | 1297.9 | 319.9 | 0.07 | 3191610 | 1.3 | 219 |
| 1m-90pct-skew-high-control | A | 10 | 2898.8 | 2980.4 | 2540.6 | 0.00 | 48950530 | 8.8 | 243 |
| 1m-90pct-skew-high-control | B | 10 | 2554.0 | 2658.4 | 1979.3 | 0.00 | 37356366 | 7.4 | 242 |
| 1m-90pct-skew-high-control | C | 10 | 808.6 | 1003.6 | 319.8 | 0.00 | 3191904 | 1.3 | 240 |
| 1m-90pct-skew-high-control | static | 10 | 886.0 | 1072.4 | 320.3 | 0.01 | 3191904 | 1.3 | 231 |
| 1m-90pct-skew-high-control | adaptive | 10 | 897.2 | 1093.7 | 319.8 | 0.07 | 3191904 | 1.3 | 225 |
| stale-stats-reversal | A | 10 | 2879.5 | 2941.4 | 2542.7 | 0.00 | 48950475 | 12.8 | 254 |
| stale-stats-reversal | B | 10 | 2527.9 | 2679.7 | 1981.5 | 0.00 | 37342846 | 9.9 | 252 |
| stale-stats-reversal | C | 10 | 763.1 | 887.5 | 320.5 | 0.00 | 3191610 | 1.3 | 248 |
| stale-stats-reversal | static | 10 | 2864.7 | 3157.2 | 2541.8 | 0.01 | 48950475 | 12.8 | 256 |
| stale-stats-reversal | adaptive | 10 | 787.7 | 986.6 | 360.1 | 6.50 | 4017184 | 2.3 | 254 |
