# TPC-DS benchmark results

See the [benchmark index](README.md) for the test machine, engine builds,
measurement definitions, coverage, and summary across benchmarks.

## Scale 1

qdb re-run 2026-12-06 in SQL mode at scale 1, one run per query on the
Apple M5 Pro.

All 99 queries (103 query executions) completed with status `OK`; no failures.
For q14, q23, q24 and q39, the table sums both parts before rounding.
Runner-reported totals: processing **4.508 s**, CPU **26.661 s**.
Compilation is excluded from processing: planning **0.445 s**, kernel build
**0.444 s**, JIT **43.168 s**. The runner rounds cumulative totals to
milliseconds after each query execution.
The DuckDB column is still the 2026-08-22 run.

| Query | qdb (s) | DuckDB (s) | qdb ÷ DuckDB |
| --- | --- | --- | --- |
| q1 | 0.015 | 0.030 | 0.50× |
| q2 | 0.034 | 0.050 | 0.69× |
| q3 | 0.025 | 0.030 | 0.85× |
| q4 | 0.083 | 0.120 | 0.69× |
| q5 | 0.046 | 0.050 | 0.92× |
| q6 | 0.018 | 0.030 | 0.59× |
| q7 | 0.063 | 0.050 | 1.27× |
| q8 | 0.027 | 0.030 | 0.88× |
| q9 | 0.056 | 0.050 | 1.12× |
| q10 | 0.055 | 0.050 | 1.09× |
| q11 | 0.051 | 0.090 | 0.56× |
| q12 | 0.016 | 0.030 | 0.53× |
| q13 | 0.101 | 0.090 | 1.12× |
| q14 | 0.124 | 0.150 | 0.83× |
| q15 | 0.022 | 0.040 | 0.54× |
| q16 | 0.052 | 0.060 | 0.86× |
| q17 | 0.046 | 0.050 | 0.93× |
| q18 | 0.079 | 0.070 | 1.13× |
| q19 | 0.037 | 0.040 | 0.93× |
| q20 | 0.019 | 0.030 | 0.64× |
| q21 | 0.023 | 0.020 | 1.15× |
| q22 | 0.061 | 0.090 | 0.68× |
| q23 | 0.180 | 0.150 | 1.20× |
| q24 | 0.060 | 0.050 | 1.20× |
| q25 | 0.046 | 0.060 | 0.76× |
| q26 | 0.054 | 0.060 | 0.90× |
| q27 | 0.061 | 0.070 | 0.87× |
| q28 | 0.064 | 0.050 | 1.29× |
| q29 | 0.044 | 0.060 | 0.73× |
| q30 | 0.024 | 0.030 | 0.79× |
| q31 | 0.044 | 0.040 | 1.10× |
| q32 | 0.033 | 0.040 | 0.82× |
| q33 | 0.030 | 0.040 | 0.74× |
| q34 | 0.033 | 0.040 | 0.81× |
| q35 | 0.040 | 0.070 | 0.58× |
| q36 | 0.043 | 0.050 | 0.87× |
| q37 | 0.017 | 0.020 | 0.87× |
| q38 | 0.028 | 0.040 | 0.71× |
| q39 | 0.051 | 0.070 | 0.72× |
| q40 | 0.030 | 0.040 | 0.75× |
| q41 | 0.007 | 0.010 | 0.67× |
| q42 | 0.022 | 0.030 | 0.73× |
| q43 | 0.023 | 0.040 | 0.58× |
| q44 | 0.032 | 0.040 | 0.81× |
| q45 | 0.019 | 0.030 | 0.62× |
| q46 | 0.058 | 0.070 | 0.83× |
| q47 | 0.070 | 0.060 | 1.17× |
| q48 | 0.050 | 0.070 | 0.72× |
| q49 | 0.042 | 0.060 | 0.70× |
| q50 | 0.031 | 0.040 | 0.77× |
| q51 | 0.056 | 0.080 | 0.70× |
| q52 | 0.022 | 0.030 | 0.73× |
| q53 | 0.024 | 0.030 | 0.79× |
| q54 | 0.040 | 0.040 | 0.99× |
| q55 | 0.021 | 0.030 | 0.72× |
| q56 | 0.030 | 0.040 | 0.76× |
| q57 | 0.050 | 0.040 | 1.24× |
| q58 | 0.045 | 0.040 | 1.12× |
| q59 | 0.042 | 0.070 | 0.61× |
| q60 | 0.031 | 0.040 | 0.78× |
| q61 | 0.041 | 0.020 | 2.04× |
| q62 | 0.021 | 0.030 | 0.69× |
| q63 | 0.024 | 0.030 | 0.81× |
| q64 | 0.106 | 0.100 | 1.06× |
| q65 | 0.041 | 0.040 | 1.02× |
| q66 | 0.047 | 0.040 | 1.18× |
| q67 | 0.235 | 0.140 | 1.68× |
| q68 | 0.064 | 0.070 | 0.91× |
| q69 | 0.038 | 0.060 | 0.64× |
| q70 | 0.044 | 0.040 | 1.11× |
| q71 | 0.033 | 0.040 | 0.81× |
| q72 | 0.079 | 0.090 | 0.88× |
| q73 | 0.031 | 0.040 | 0.77× |
| q74 | 0.034 | 0.090 | 0.38× |
| q75 | 0.048 | 0.060 | 0.80× |
| q76 | 0.029 | 0.040 | 0.73× |
| q77 | 0.050 | 0.050 | 1.00× |
| q78 | 0.069 | 0.070 | 0.99× |
| q79 | 0.054 | 0.070 | 0.77× |
| q80 | 0.061 | 0.070 | 0.87× |
| q81 | 0.021 | 0.020 | 1.05× |
| q82 | 0.020 | 0.030 | 0.65× |
| q83 | 0.023 | 0.020 | 1.17× |
| q84 | 0.020 | 0.030 | 0.68× |
| q85 | 0.063 | 0.060 | 1.05× |
| q86 | 0.014 | 0.030 | 0.48× |
| q87 | 0.032 | 0.040 | 0.79× |
| q88 | 0.045 | 0.050 | 0.89× |
| q89 | 0.027 | 0.030 | 0.90× |
| q90 | 0.012 | 0.020 | 0.60× |
| q91 | 0.031 | 0.030 | 1.04× |
| q92 | 0.026 | 0.030 | 0.88× |
| q93 | 0.028 | 0.050 | 0.56× |
| q94 | 0.037 | 0.040 | 0.93× |
| q95 | 0.183 | 0.210 | 0.87× |
| q96 | 0.020 | 0.020 | 0.98× |
| q97 | 0.048 | 0.040 | 1.20× |
| q98 | 0.026 | 0.040 | 0.65× |
| q99 | 0.034 | 0.030 | 1.13× |
| **total** | **4.508** | **5.13** | **0.88×** |

## Scale 10

qdb re-run 2026-12-06 in SQL mode at scale 10, one run per query on the
Apple M5 Pro.

All 99 queries (103 query executions) completed with status `OK`; no failures.
For q14, q23, q24 and q39, the table sums both parts before rounding.
Runner-reported totals: processing **19.081 s**, CPU **259.192 s**.
Compilation is excluded from processing: planning **0.596 s**, kernel build
**0.476 s**, JIT **42.911 s**. The runner rounds cumulative totals to
milliseconds after each query execution.
The DuckDB column is still the 2026-08-22 run.

| Query | qdb (s) | DuckDB (s) | qdb ÷ DuckDB |
| --- | --- | --- | --- |
| q1 | 0.046 | 0.070 | 0.65× |
| q2 | 0.118 | 0.100 | 1.18× |
| q3 | 0.066 | 0.070 | 0.95× |
| q4 | 0.640 | 0.440 | 1.46× |
| q5 | 0.229 | 0.130 | 1.76× |
| q6 | 0.047 | 0.090 | 0.52× |
| q7 | 0.136 | 0.120 | 1.13× |
| q8 | 0.078 | 0.120 | 0.65× |
| q9 | 0.450 | 0.420 | 1.07× |
| q10 | 0.100 | 0.100 | 1.00× |
| q11 | 0.381 | 0.320 | 1.19× |
| q12 | 0.029 | 0.050 | 0.58× |
| q13 | 0.224 | 0.220 | 1.02× |
| q14 | 1.005 | 0.620 | 1.62× |
| q15 | 0.042 | 0.100 | 0.42× |
| q16 | 0.083 | 0.080 | 1.04× |
| q17 | 0.125 | 0.110 | 1.14× |
| q18 | 0.152 | 0.110 | 1.39× |
| q19 | 0.099 | 0.120 | 0.83× |
| q20 | 0.037 | 0.050 | 0.74× |
| q21 | 0.114 | 0.040 | 2.85× |
| q22 | 0.900 | 0.920 | 0.98× |
| q23 | 1.302 | 1.010 | 1.29× |
| q24 | 0.200 | 0.260 | 0.77× |
| q25 | 0.128 | 0.140 | 0.92× |
| q26 | 0.087 | 0.060 | 1.46× |
| q27 | 0.132 | 0.120 | 1.10× |
| q28 | 0.424 | 0.330 | 1.29× |
| q29 | 0.104 | 0.140 | 0.74× |
| q30 | 0.094 | 0.100 | 0.94× |
| q31 | 0.100 | 0.100 | 1.00× |
| q32 | 0.054 | 0.040 | 1.36× |
| q33 | 0.112 | 0.090 | 1.25× |
| q34 | 0.090 | 0.100 | 0.90× |
| q35 | 0.099 | 0.170 | 0.58× |
| q36 | 0.115 | 0.140 | 0.82× |
| q37 | 0.105 | 0.040 | 2.64× |
| q38 | 0.147 | 0.140 | 1.05× |
| q39 | 0.283 | 0.170 | 1.66× |
| q40 | 0.099 | 0.080 | 1.24× |
| q41 | 0.029 | 0.020 | 1.44× |
| q42 | 0.064 | 0.070 | 0.91× |
| q43 | 0.066 | 0.070 | 0.94× |
| q44 | 0.187 | 0.040 | 4.68× |
| q45 | 0.032 | 0.080 | 0.40× |
| q46 | 0.156 | 0.200 | 0.78× |
| q47 | 0.215 | 0.170 | 1.26× |
| q48 | 0.161 | 0.170 | 0.94× |
| q49 | 0.176 | 0.150 | 1.17× |
| q50 | 0.080 | 0.100 | 0.80× |
| q51 | 0.299 | 0.430 | 0.70× |
| q52 | 0.064 | 0.070 | 0.91× |
| q53 | 0.070 | 0.070 | 1.01× |
| q54 | 0.098 | 0.090 | 1.08× |
| q55 | 0.058 | 0.060 | 0.96× |
| q56 | 0.115 | 0.090 | 1.28× |
| q57 | 0.123 | 0.100 | 1.23× |
| q58 | 0.091 | 0.100 | 0.91× |
| q59 | 0.175 | 0.150 | 1.16× |
| q60 | 0.115 | 0.100 | 1.15× |
| q61 | 0.142 | 0.040 | 3.56× |
| q62 | 0.048 | 0.050 | 0.96× |
| q63 | 0.068 | 0.070 | 0.98× |
| q64 | 0.509 | 0.250 | 2.04× |
| q65 | 0.163 | 0.110 | 1.48× |
| q66 | 0.104 | 0.080 | 1.30× |
| q67 | 1.660 | 0.880 | 1.89× |
| q68 | 0.170 | 0.180 | 0.94× |
| q69 | 0.085 | 0.100 | 0.85× |
| q70 | 0.252 | 0.090 | 2.80× |
| q71 | 0.119 | 0.130 | 0.92× |
| q72 | 0.487 | 0.190 | 2.56× |
| q73 | 0.083 | 0.090 | 0.92× |
| q74 | 0.233 | 0.230 | 1.02× |
| q75 | 0.226 | 0.310 | 0.73× |
| q76 | 0.112 | 0.130 | 0.86× |
| q77 | 0.175 | 0.150 | 1.17× |
| q78 | 0.458 | 0.370 | 1.24× |
| q79 | 0.145 | 0.170 | 0.85× |
| q80 | 0.419 | 0.210 | 1.99× |
| q81 | 0.076 | 0.080 | 0.95× |
| q82 | 0.111 | 0.060 | 1.86× |
| q83 | 0.041 | 0.030 | 1.37× |
| q84 | 0.046 | 0.050 | 0.91× |
| q85 | 0.105 | 0.140 | 0.75× |
| q86 | 0.033 | 0.050 | 0.66× |
| q87 | 0.205 | 0.150 | 1.37× |
| q88 | 0.326 | 0.290 | 1.13× |
| q89 | 0.087 | 0.080 | 1.09× |
| q90 | 0.029 | 0.030 | 0.95× |
| q91 | 0.051 | 0.060 | 0.85× |
| q92 | 0.046 | 0.050 | 0.91× |
| q93 | 0.078 | 0.150 | 0.52× |
| q94 | 0.063 | 0.070 | 0.89× |
| q95 | 0.481 | 0.450 | 1.07× |
| q96 | 0.049 | 0.050 | 0.98× |
| q97 | 0.293 | 0.130 | 2.25× |
| q98 | 0.074 | 0.100 | 0.74× |
| q99 | 0.078 | 0.080 | 0.97× |
| **total** | **19.081** | **15.89** | **1.20×** |

## Scale 100

qdb re-run 2026-12-09 in SQL mode at scale 100, one run per query on the
Apple M5 Pro.

All 99 queries (103 query executions), including q78 and q80, completed with
status `OK`; no failures. For q14, q23, q24 and q39, the table sums both parts
before rounding.
Runner-reported totals: processing **120.023 s**, CPU **1887.675 s**.
Compilation is excluded from processing: planning **3.181 s**, kernel build
**0.606 s**, JIT **44.407 s**. The runner rounds cumulative totals to
milliseconds after each query execution.
The DuckDB column is still the 2026-08-22 run.

| Query | qdb (s) | DuckDB (s) | qdb ÷ DuckDB |
|---|---|---|---|
| q1 | 0.134 | 0.200 | 0.67× |
| q2 | 0.902 | 0.520 | 1.73× |
| q3 | 0.428 | 0.430 | 0.99× |
| q4 | 5.553 | 3.560 | 1.56× |
| q5 | 1.210 | 1.200 | 1.01× |
| q6 | 0.333 | 0.610 | 0.55× |
| q7 | 0.849 | 0.850 | 1.00× |
| q8 | 0.501 | 0.640 | 0.78× |
| q9 | 4.048 | 3.250 | 1.25× |
| q10 | 0.401 | 0.410 | 0.98× |
| q11 | 3.541 | 2.160 | 1.64× |
| q12 | 0.132 | 0.180 | 0.73× |
| q13 | 1.545 | 1.800 | 0.86× |
| q14 | 6.316 | 7.720 | 0.82× |
| q15 | 0.114 | 0.220 | 0.52× |
| q16 | 0.102 | 0.150 | 0.68× |
| q17 | 0.869 | 0.770 | 1.13× |
| q18 | 0.272 | 0.360 | 0.76× |
| q19 | 0.666 | 0.730 | 0.91× |
| q20 | 0.059 | 0.110 | 0.53× |
| q21 | 0.069 | 0.080 | 0.86× |
| q22 | 0.783 | 2.070 | 0.38× |
| q23 | 13.012 | 12.70 | 1.02× |
| q24 | 1.260 | 1.990 | 0.63× |
| q25 | 0.867 | 0.940 | 0.92× |
| q26 | 0.140 | 0.200 | 0.70× |
| q27 | 0.928 | 0.840 | 1.11× |
| q28 | 4.063 | 2.980 | 1.36× |
| q29 | 0.847 | 0.960 | 0.88× |
| q30 | 0.190 | 0.170 | 1.12× |
| q31 | 0.842 | 0.740 | 1.14× |
| q32 | 0.052 | 0.090 | 0.58× |
| q33 | 0.661 | 0.680 | 0.97× |
| q34 | 0.640 | 0.670 | 0.95× |
| q35 | 0.564 | 0.810 | 0.70× |
| q36 | 0.831 | 1.020 | 0.82× |
| q37 | 0.098 | 0.140 | 0.70× |
| q38 | 1.226 | 0.800 | 1.53× |
| q39 | 0.368 | 0.330 | 1.11× |
| q40 | 0.114 | 0.200 | 0.57× |
| q41 | 0.056 | 0.040 | 1.39× |
| q42 | 0.473 | 0.450 | 1.05× |
| q43 | 0.611 | 0.530 | 1.15× |
| q44 | 1.638 | 1.140 | 1.44× |
| q45 | 0.187 | 0.290 | 0.65× |
| q46 | 1.243 | 1.370 | 0.91× |
| q47 | 1.870 | 1.170 | 1.60× |
| q48 | 1.216 | 1.240 | 0.98× |
| q49 | 1.128 | 1.290 | 0.87× |
| q50 | 0.642 | 0.780 | 0.82× |
| q51 | 2.288 | 2.910 | 0.79× |
| q52 | 0.490 | 0.470 | 1.04× |
| q53 | 0.490 | 0.480 | 1.02× |
| q54 | 0.579 | 0.630 | 0.92× |
| q55 | 0.434 | 0.470 | 0.92× |
| q56 | 0.649 | 0.690 | 0.94× |
| q57 | 0.700 | 0.360 | 1.94× |
| q58 | 0.509 | 0.590 | 0.86× |
| q59 | 1.721 | 1.370 | 1.26× |
| q60 | 0.702 | 0.740 | 0.95× |
| q61 | 0.014 | 0.090 | 0.16× |
| q62 | 0.314 | 0.210 | 1.49× |
| q63 | 0.481 | 0.480 | 1.00× |
| q64 | 3.824 | 2.400 | 1.59× |
| q65 | 1.457 | 0.880 | 1.66× |
| q66 | 0.397 | 0.470 | 0.85× |
| q67 | 5.244 | 11.69 | 0.45× |
| q68 | 1.289 | 1.520 | 0.85× |
| q69 | 0.402 | 0.440 | 0.91× |
| q70 | 1.891 | 0.710 | 2.66× |
| q71 | 0.719 | 0.840 | 0.86× |
| q72 | 0.603 | 1.120 | 0.54× |
| q73 | 0.576 | 0.660 | 0.87× |
| q74 | 2.288 | 1.840 | 1.24× |
| q75 | 2.233 | 1.820 | 1.23× |
| q76 | 0.824 | 1.060 | 0.78× |
| q77 | 0.971 | 1.100 | 0.88× |
| q78 | 3.720 | 3.070 | 1.21× |
| q79 | 1.277 | 1.470 | 0.87× |
| q80 | 1.386 | 1.870 | 0.74× |
| q81 | 0.175 | 0.170 | 1.03× |
| q82 | 0.180 | 0.240 | 0.75× |
| q83 | 0.058 | 0.120 | 0.49× |
| q84 | 0.098 | 0.130 | 0.75× |
| q85 | 0.411 | 0.830 | 0.50× |
| q86 | 0.182 | 0.200 | 0.91× |
| q87 | 1.478 | 0.910 | 1.62× |
| q88 | 3.187 | 2.690 | 1.18× |
| q89 | 0.655 | 0.560 | 1.17× |
| q90 | 0.177 | 0.130 | 1.36× |
| q91 | 0.064 | 0.120 | 0.53× |
| q92 | 0.204 | 0.220 | 0.93× |
| q93 | 0.553 | 1.360 | 0.41× |
| q94 | 0.278 | 0.360 | 0.77× |
| q95 | 4.592 | 2.630 | 1.75× |
| q96 | 0.375 | 0.380 | 0.99× |
| q97 | 3.330 | 0.990 | 3.36× |
| q98 | 0.471 | 0.550 | 0.86× |
| q99 | 0.490 | 0.240 | 2.04× |
| **total** | **120.023** | **117.86** | **1.02×** |

## Distributed runs (4 nodes)

Distributed runs on a 4-node cluster were made on 2026-12-10 at scale 10. They
are separate from the single-machine results above and are not included in the
benchmark index summary. ClickHouse was not rerun: its columns come from the
2026-11-14/15 run with ClickHouse 26.8.37 (the LTS series), and the ratios are
recomputed from the new qdb values.

### Cluster

- **Hardware:** 4 × Hetzner Cloud CCX13 (2 dedicated vCPU, 8 GB RAM, about
  75 GB usable local disk each), location fsn1, private network between the
  nodes (MTU 1450, iperf3 about 8.9 Gbit/s per stream), image ubuntu-26.04.
  The 2 vCPU are one AMD EPYC Milan core with 2 SMT threads (`lscpu`:
  `AMD EPYC-Milan Processor` on all four nodes); Ubuntu 26.04.1 LTS, kernel
  7.0.0-44-generic.
- **Data:** TPC-DS SF10 Parquet with decimals stored as double, a full copy on
  every node.
- **qdb:** `qdbd` from master `da415a01`, Debian packages 0.5.2-54 from
  Actions run 48420238079, one 4-node cluster, network poller epoll
  (`--net:poller=epoll`), extent memory allocator
  (`--memory:allocator=extent`). Queries are the `benchmark/tpcds` templates
  with the SF10 parameters. qdb runs the original TPC-DS SQL.
- **ClickHouse:** 26.8.37, MergeTree tables, set up following the
  [ClickHouse TPC-DS guide](https://clickhouse.com/docs/getting-started/example-datasets/tpcds),
  with the DDL from ClickHouse's `tests/benchmarks/tpc-ds` and the guide's
  settings (`join_use_nulls`, `group_by_use_nulls`, `UNION`/`INTERSECT`
  default `DISTINCT`, ...). The 4-shard layout is ours; the guide does not
  describe one:
  - Sales and returns tables are sharded by ticket or order number, so a sale
    and its returns are on one node; `inventory` is sharded by item; the 17
    dimension tables are fully copied to every node.
  - `distributed_product_mode=local`, except q72, which uses `global`.
  - After loading, `OPTIMIZE TABLE ... FINAL`.
  - 18 queries (marked \*) are decorrelated or otherwise rewritten for
    ClickHouse only. The mechanical `+ 30 days` to `INTERVAL 30 DAY`
    substitution is not counted as a rewrite.
- **Measurement:** execution time only: qdb `X-Qdb-Execute-Seconds`,
  ClickHouse `clickhouse-client --time`. Each query is the best of 3 hot runs
  after 1 cold run; the page cache is dropped before the cold run. Loading
  into MergeTree (about 96 s for SF10, plus `OPTIMIZE TABLE ... FINAL`),
  planning, JIT compilation and wall time are excluded. Totals are the sums
  of the per-query values. Ratios use the rounded values shown.

### Scale 10

103 query executions (99 queries; q14, q23, q24 and q39 have two parts, shown
separately). qdb completed all of them; ClickHouse completed 102. 98 of 103
qdb answers match DuckDB 2.0.1 on the same Parquet and rendered queries; q31,
q65, q71, q77 and q78 differ as noted under the table. Peak `qdbd` RSS per
node: 1.9-2.0 GiB.

| Query | qdb (s) | ClickHouse (s) | qdb ÷ ClickHouse |
| --- | --- | --- | --- |
| q01\* | 0.150 | 0.227 | 0.66× |
| q02 | 0.295 | 0.633 | 0.47× |
| q03 | 0.202 | 0.196 | 1.03× |
| q04 | 3.204 | 5.180 | 0.62× |
| q05 | 0.635 | 0.947 | 0.67× |
| q06\* | 0.209 | 0.391 | 0.53× |
| q07 | 0.505 | 0.257 | 1.96× |
| q08 | 0.246 | 0.123 | 2.00× |
| q09 | 1.672 | 0.754 | 2.22× |
| q10\* | 0.228 | 0.232 | 0.98× |
| q11\* | 2.007 | 4.580 | 0.44× |
| q12 | 0.076 | 0.060 | 1.27× |
| q13 | 0.772 | 0.424 | 1.82× |
| q14_1 | 1.741 | 3.101 | 0.56× |
| q14_2 | 1.729 | 2.145 | 0.81× |
| q15 | 0.078 | 0.111 | 0.70× |
| q16\* | 0.133 | 0.603 | 0.22× |
| q17 | 0.381 | 0.273 | 1.40× |
| q18 | 0.274 | 0.317 | 0.86× |
| q19 | 0.294 | 0.556 | 0.53× |
| q20 | 0.045 | 0.074 | 0.61× |
| q21 | 0.159 | 0.178 | 0.89× |
| q22 | 1.525 | 0.868 | 1.76× |
| q23_1 | 3.040 | 8.211 | 0.37× |
| q23_2 | 3.305 | 7.984 | 0.41× |
| q24_1 | 0.286 | 0.478 | 0.60× |
| q24_2 | 0.310 | 0.477 | 0.65× |
| q25 | 0.427 | 0.267 | 1.60× |
| q26 | 0.168 | 0.151 | 1.11× |
| q27 | 0.461 | 0.264 | 1.75× |
| q28 | 1.613 | 0.555 | 2.91× |
| q29 | 0.364 | 0.295 | 1.23× |
| q30\* | 0.139 | 0.163 | 0.85× |
| q31\* | 0.494† | 3.743 | 0.13× |
| q32\* | 0.063 | 0.095 | 0.66× |
| q33 | 0.417 | 0.238 | 1.75× |
| q34 | 0.327 | 0.220 | 1.49× |
| q35\* | 0.342 | 0.279 | 1.23× |
| q36 | 0.556 | 0.188 | 2.96× |
| q37 | 0.104 | 0.653 | 0.16× |
| q38 | 0.712 | 1.114 | 0.64× |
| q39_1 | 0.313 | 2.732 | 0.11× |
| q39_2 | 0.311 | 2.644 | 0.12× |
| q40 | 0.083 | 0.088 | 0.94× |
| q41 | 0.054 | 0.031 | 1.74× |
| q42 | 0.224 | 0.286 | 0.78× |
| q43 | 0.303 | 1.009 | 0.30× |
| q44 | 0.715 | 0.241 | 2.97× |
| q45 | 0.098 | 0.093 | 1.05× |
| q46 | 0.604 | 0.329 | 1.84× |
| q47\* | 1.254 | 5.746 | 0.22× |
| q48 | 0.697 | 0.338 | 2.06× |
| q49 | 0.501 | 0.348 | 1.44× |
| q50 | 0.343 | 0.221 | 1.55× |
| q51 | 1.003 | 3.380 | 0.30× |
| q52 | 0.222 | 0.268 | 0.83× |
| q53 | 0.226 | 0.530 | 0.43× |
| q54 | 0.091 | 0.718 | 0.13× |
| q55 | 0.205 | 0.270 | 0.76× |
| q56 | 0.305 | 0.221 | 1.38× |
| q57\* | 0.554 | 5.246 | 0.11× |
| q58\* | 0.293 | 0.150 | 1.95× |
| q59 | 0.756 | 1.091 | 0.69× |
| q60 | 0.343 | 0.249 | 1.38× |
| q61 | 0.025 | 0.054 | 0.46× |
| q62 | 0.189 | 0.097 | 1.95× |
| q63 | 0.226 | 0.559 | 0.40× |
| q64 | 2.761 | 0.672 | 4.11× |
| q65 | 0.739† | 1.269 | 0.58× |
| q66\* | 0.382 | 0.222 | 1.72× |
| q67 | 1.898 | 11.417 | 0.17× |
| q68 | 0.546 | 0.335 | 1.63× |
| q69\* | 0.233 | 0.217 | 1.07× |
| q70 | 0.907 | 0.366 | 2.48× |
| q71 | 0.292† | 0.184 | 1.59× |
| q72 | 2.241 | `MEMORY_LIMIT_EXCEEDED`‡ | - |
| q73 | 0.271 | 0.215 | 1.26× |
| q74 | 1.346 | 3.311 | 0.41× |
| q75\* | 0.714 | 1.573 | 0.45× |
| q76 | 0.388 | 0.223 | 1.74× |
| q77 | 0.469† | 0.241 | 1.95× |
| q78 | 2.092§ | 6.983 | 0.30× |
| q79 | 0.565 | 0.372 | 1.52× |
| q80 | 0.733 | 0.383 | 1.91× |
| q81\* | 0.113 | 0.164 | 0.69× |
| q82 | 0.123 | 0.816 | 0.15× |
| q83 | 0.072 | 0.089 | 0.81× |
| q84 | 0.104 | 0.115 | 0.90× |
| q85 | 0.239 | 0.324 | 0.74× |
| q86 | 0.117 | 0.068 | 1.72× |
| q87 | 0.718 | 1.206 | 0.60× |
| q88 | 1.240 | 0.763 | 1.63× |
| q89 | 0.305 | 8.104 | 0.04× |
| q90 | 0.083 | 0.084 | 0.99× |
| q91 | 0.089 | 0.093 | 0.96× |
| q92\* | 0.107 | 0.081 | 1.32× |
| q93 | 0.275 | 0.466 | 0.59× |
| q94\* | 0.146 | 0.281 | 0.52× |
| q95 | 0.284 | 3.768 | 0.08× |
| q96 | 0.183 | 0.093 | 1.97× |
| q97 | 1.019 | 1.199 | 0.85× |
| q98 | 0.230 | 0.105 | 2.19× |
| q99 | 0.323 | 0.164 | 1.97× |
| **total (102 queries)** | **59.73** | **120.51** | **0.50×** |

The total covers the 102 queries both systems completed (q72 excluded); qdb
over all 103 executions: 61.97 s.

\* Rewritten for ClickHouse; qdb runs the original SQL.

† Same rows as DuckDB; rows that tie in `ORDER BY` come in a different order.

‡ ClickHouse failed q72 with `MEMORY_LIMIT_EXCEEDED` (server limit 5.89 GiB)
while broadcasting `inventory` under `distributed_product_mode=global`.

§ Two rows differ in `ratio`, a quotient rounded to 2 decimals that is exactly
halfway (78/80 = 0.975, 71/40 = 1.775): qdb prints 0.98 and 1.78, DuckDB 0.97
and 1.77.

## Distributed runs, TPDE (1, 2 and 4 × CCX53)

Runs on 1, 2 and 4 Hetzner CCX53 nodes were made on 2026-12-09 and 2026-12-10
at scale 100, qdb only. They are separate from the single-machine results above
and are not included in the benchmark index summary.

### Cluster

- **Hardware:** Hetzner Cloud CCX53 (32 dedicated vCPU, 128 GB RAM), location
  fsn1, private network between the nodes (MTU 1450), image ubuntu-26.04. The
  same stand ran 4 nodes, then 2 (nodes 3 and 4 removed), then 1.
- **CPU and OS:** AMD EPYC Milan (`lscpu`: `AMD EPYC-Milan Processor`) on all
  nodes. The 32 vCPU are 16 cores with 2 SMT threads each, with 512 KiB L2 per
  core and 32 MiB L3; no AVX-512. Ubuntu 26.04.1 LTS, kernel 7.0.0-44-generic.
- **Data:** TPC-DS SF100 Parquet with decimals stored as double, a full copy on
  every node.
- **qdb:** `qdbd` from master `da415a01`, Debian packages 0.5.2-54 from
  Actions run 48420238079, flags `--kernel:backend=tpde --actors:threads=3
  --memory:allocator=extent` (kernels built by TPDE, three actor threads,
  extent memory allocator). `--net:io_threads` was removed in #837 and
  replaced by the actor thread budget: `--actors:threads=3` (the default) has
  the threads of the former `--net:io_threads=2`. The plan width is
  nodes × 32. The 1-node runs use the same `qdbd` cluster with one node.
  Queries are the `benchmark/tpcds` templates; qdb runs the original TPC-DS SQL.
- **Measurement:** execution time only (`X-Qdb-Execute-Seconds`). Each query
  is the best of 3 hot runs after 1 cold run; the page cache is dropped on all
  nodes before the cold run. Planning, kernel build and wall time are
  excluded. Totals are the sums of the per-query values; the last column is
  the 1-node time divided by the 4-node time. Ratios use the rounded values
  shown.

### Scale 100

103 query executions (99 queries; q14, q23, q24 and q39 have two parts, shown
separately), all completed in all three configurations. The answers were
compared with an earlier qdb run on the same data (no DuckDB check at scale
100): all equal, except q31, q44, q65, q71, q73 and q77, as noted under the
table. Peak `qdbd` RSS per node: 32.7 GiB on 1 node, 23.5 GiB on 2, 18.4 GiB
on 4; the extent allocator does not return memory to the system.

| Query | 1 node (s) | 2 nodes (s) | 4 nodes (s) | 1 node ÷ 4 nodes |
| --- | --- | --- | --- | --- |
| q01 | 0.367 | 0.662 | 0.598 | 0.61× |
| q02 | 2.306 | 1.230 | 0.710 | 3.25× |
| q03 | 0.610 | 0.369 | 0.223 | 2.74× |
| q04 | 11.654 | 19.196 | 12.394 | 0.94× |
| q05 | 4.941 | 2.741 | 1.572 | 3.14× |
| q06 | 0.822 | 0.594 | 0.481 | 1.71× |
| q07 | 1.448 | 1.127 | 0.746 | 1.94× |
| q08 | 1.294 | 0.686 | 0.580 | 2.23× |
| q09 | 13.278 | 7.123 | 3.492 | 3.80× |
| q10 | 0.964 | 0.482 | 0.344 | 2.80× |
| q11 | 7.183 | 11.806 | 7.886 | 0.91× |
| q12 | 0.251 | 0.157 | 0.148 | 1.70× |
| q13 | 5.806 | 3.256 | 1.923 | 3.02× |
| q14_1 | 7.979 | 7.319 | 4.586 | 1.74× |
| q14_2 | 8.477 | 7.343 | 4.975 | 1.70× |
| q15 | 0.533 | 0.690 | 0.686 | 0.78× |
| q16 | 0.271 | 0.328 | 0.255 | 1.06× |
| q17 | 1.342 | 0.817 | 0.529 | 2.54× |
| q18 | 0.941 | 0.627 | 0.614 | 1.53× |
| q19 | 1.063 | 0.688 | 0.399 | 2.66× |
| q20 | 0.232 | 0.258 | 0.159 | 1.46× |
| q21 | 0.583 | 0.733 | 0.422 | 1.38× |
| q22 | 1.906 | 1.472 | 1.112 | 1.71× |
| q23_1 | 13.422 | 11.665 | 7.680 | 1.75× |
| q23_2 | 13.408 | 12.216 | 7.311 | 1.83× |
| q24_1 | 1.161 | 0.801 | 0.600 | 1.94× |
| q24_2 | 1.149 | 0.796 | 0.599 | 1.92× |
| q25 | 1.268 | 0.740 | 0.441 | 2.88× |
| q26 | 0.342 | 0.480 | 0.378 | 0.90× |
| q27 | 1.405 | 0.995 | 0.763 | 1.84× |
| q28 | 18.037 | 9.677 | 4.748 | 3.80× |
| q29 | 1.255 | 0.733 | 0.432 | 2.91× |
| q30 | 0.600 | 0.446 | 0.491 | 1.22× |
| q31† | 1.596 | 1.207 | 0.858 | 1.86× |
| q32 | 0.174 | 0.186 | 0.169 | 1.03× |
| q33 | 1.045 | 0.577 | 0.327 | 3.20× |
| q34 | 1.318 | 0.957 | 0.797 | 1.65× |
| q35 | 1.248 | 0.989 | 0.660 | 1.89× |
| q36 | 1.447 | 1.109 | 0.742 | 1.95× |
| q37 | 0.257 | 0.255 | 0.226 | 1.14× |
| q38 | 2.762 | 3.039 | 2.243 | 1.23× |
| q39_1 | 0.663 | 0.690 | 0.706 | 0.94× |
| q39_2 | 0.647 | 0.650 | 0.685 | 0.94× |
| q40 | 0.450 | 0.314 | 0.237 | 1.90× |
| q41 | 0.489 | 0.469 | 0.456 | 1.07× |
| q42 | 0.699 | 0.391 | 0.226 | 3.09× |
| q43 | 1.882 | 1.164 | 0.888 | 2.12× |
| q44¶ | 3.095 | 1.601 | 0.860 | 3.60× |
| q45 | 0.849 | 0.810 | 0.799 | 1.06× |
| q46 | 2.145 | 1.434 | 0.926 | 2.32× |
| q47 | 3.936 | 6.174 | 3.882 | 1.01× |
| q48 | 5.375 | 3.331 | 2.075 | 2.59× |
| q49 | 2.300 | 1.280 | 0.738 | 3.12× |
| q50 | 0.956 | 0.634 | 0.440 | 2.17× |
| q51 | 5.520 | 3.699 | 2.446 | 2.26× |
| q52 | 0.714 | 0.401 | 0.249 | 2.87× |
| q53 | 0.862 | 0.568 | 0.380 | 2.27× |
| q54 | 0.960 | 0.640 | 0.436 | 2.20× |
| q55 | 0.723 | 0.418 | 0.217 | 3.33× |
| q56 | 1.005 | 0.540 | 0.304 | 3.31× |
| q57 | 1.874 | 3.098 | 1.991 | 0.94× |
| q58 | 0.770 | 0.449 | 0.261 | 2.95× |
| q59 | 3.840 | 2.062 | 1.211 | 3.17× |
| q60 | 1.139 | 0.650 | 0.404 | 2.82× |
| q61 | 0.103 | 0.126 | 0.134 | 0.77× |
| q62 | 0.951 | 1.045 | 0.950 | 1.00× |
| q63 | 0.845 | 0.552 | 0.359 | 2.35× |
| q64 | 7.753 | 13.013 | 7.800 | 0.99× |
| q65§ | 3.111 | 2.928 | 1.983 | 1.57× |
| q66 | 1.047 | 1.610 | 1.711 | 0.61× |
| q67 | 11.146 | 9.738 | 5.290 | 2.11× |
| q68 | 1.759 | 1.179 | 0.720 | 2.44× |
| q69 | 0.819 | 0.503 | 0.391 | 2.09× |
| q70 | 5.134 | 5.090 | 3.409 | 1.51× |
| q71‡ | 1.080 | 0.637 | 0.367 | 2.94× |
| q72 | 1.116 | 1.195 | 0.819 | 1.36× |
| q73† | 0.959 | 0.590 | 0.351 | 2.73× |
| q74 | 4.676 | 7.616 | 5.584 | 0.84× |
| q75 | 3.399 | 2.808 | 1.946 | 1.75× |
| q76 | 1.261 | 0.725 | 0.446 | 2.83× |
| q77† | 1.326 | 0.785 | 0.432 | 3.07× |
| q78 | 8.901 | 11.913 | 7.771 | 1.15× |
| q79 | 1.961 | 1.695 | 1.134 | 1.73× |
| q80 | 2.176 | 1.562 | 0.898 | 2.42× |
| q81 | 0.660 | 0.515 | 0.541 | 1.22× |
| q82 | 0.436 | 0.378 | 0.335 | 1.30× |
| q83 | 0.121 | 0.117 | 0.142 | 0.85× |
| q84 | 0.429 | 0.503 | 0.478 | 0.90× |
| q85 | 2.408 | 1.808 | 1.797 | 1.34× |
| q86 | 0.436 | 0.380 | 0.243 | 1.79× |
| q87 | 2.978 | 3.066 | 1.991 | 1.50× |
| q88 | 5.178 | 2.756 | 1.543 | 3.36× |
| q89 | 1.206 | 0.987 | 0.656 | 1.84× |
| q90 | 0.304 | 0.165 | 0.125 | 2.43× |
| q91 | 0.418 | 0.567 | 0.511 | 0.82× |
| q92 | 0.329 | 0.180 | 0.175 | 1.88× |
| q93 | 0.757 | 0.498 | 0.353 | 2.14× |
| q94 | 0.487 | 0.375 | 0.260 | 1.87× |
| q95 | 1.164 | 1.131 | 0.757 | 1.54× |
| q96 | 0.653 | 0.365 | 0.214 | 3.05× |
| q97 | 5.178 | 3.144 | 1.953 | 2.65× |
| q98 | 0.812 | 0.543 | 0.324 | 2.51× |
| q99 | 1.673 | 2.061 | 1.490 | 1.12× |
| **total** | **262.19** | **232.89** | **151.50** | **1.73×** |

† Same rows as the reference; rows that tie in `ORDER BY` come in a different
order (q31 on 1, 2 and 4 nodes, q73 on 1 and 2 nodes, q77 on 1 node).

‡ Same rows as the reference; the order follows `ext_price` values that differ
only in the last digits of the double (for example 8077.44 and
8077.4400000000005).

§ The `LIMIT 100` cuts a group of rows that tie in `ORDER BY`; the 100th row
differs from the reference.

¶ The two items at rank 10 tie in exact arithmetic, but their double averages
differ in the last digits; depending on the run, the `rnk < 11` filter keeps
10 or 11 rows.
