# TPC-DS benchmark results

See the [benchmark index](README.md) for the test machine, engine builds,
measurement definitions, coverage, and summary across benchmarks.

## Scale 1

qdb re-run 2026-12-19 (master `0053921`) in SQL mode at scale 1, one run per query on the
Apple M5 Pro.

All 99 queries (103 query executions) completed with status `OK`; no failures.
For q14, q23, q24 and q39, the table sums both parts before rounding.
Runner-reported totals: processing **3.311 s**, CPU **18.570 s**.
Compilation is excluded from processing: planning **0.451 s**, kernel build
**0.850 s**, JIT **46.192 s**. The runner rounds cumulative totals to
milliseconds after each query execution.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`pq1`).
Answers were compared with DuckDB 2.0.1 on the same Parquet and the same query texts: 50 of 99 answers are identical and 46 differ only in the last digits of DOUBLE values (relative difference below 10^-12). q31, q34 and q71 differ as noted under the table.

| Query | qdb (s) | DuckDB (s) | qdb ÷ DuckDB |
| --- | --- | --- | --- |
| q1 | 0.013 | 0.043 | 0.30× |
| q2 | 0.019 | 0.062 | 0.31× |
| q3 | 0.018 | 0.045 | 0.40× |
| q4 | 0.073 | 0.131 | 0.56× |
| q5 | 0.037 | 0.065 | 0.57× |
| q6 | 0.017 | 0.050 | 0.34× |
| q7 | 0.048 | 0.084 | 0.57× |
| q8 | 0.027 | 0.056 | 0.48× |
| q9 | 0.037 | 0.072 | 0.51× |
| q10 | 0.045 | 0.063 | 0.71× |
| q11 | 0.047 | 0.104 | 0.45× |
| q12 | 0.012 | 0.044 | 0.27× |
| q13 | 0.077 | 0.100 | 0.77× |
| q14 | 0.066 | 0.187 | 0.35× |
| q15 | 0.011 | 0.038 | 0.29× |
| q16 | 0.047 | 0.052 | 0.90× |
| q17 | 0.042 | 0.068 | 0.62× |
| q18 | 0.063 | 0.075 | 0.84× |
| q19 | 0.033 | 0.056 | 0.59× |
| q20 | 0.015 | 0.038 | 0.39× |
| q21 | 0.011 | 0.037 | 0.30× |
| q22 | 0.024 | 0.066 | 0.36× |
| q23 | 0.150 | 0.183 | 0.82× |
| q24 | 0.055 | 0.099 | 0.56× |
| q25 | 0.041 | 0.075 | 0.55× |
| q26 | 0.040 | 0.061 | 0.66× |
| q27 | 0.049 | 0.085 | 0.58× |
| q28 | 0.038 | 0.065 | 0.58× |
| q29 | 0.042 | 0.070 | 0.60× |
| q30 | 0.014 | 0.048 | 0.29× |
| q31 | 0.041† | 0.063 | 0.65× |
| q32 | 0.029 | 0.043 | 0.67× |
| q33 | 0.027 | 0.054 | 0.50× |
| q34 | 0.032‡ | 0.052 | 0.62× |
| q35 | 0.032 | 0.065 | 0.49× |
| q36 | 0.040 | 0.082 | 0.49× |
| q37 | 0.003 | 0.035 | 0.09× |
| q38 | 0.028 | 0.051 | 0.55× |
| q39 | 0.030 | 0.102 | 0.29× |
| q40 | 0.013 | 0.038 | 0.34× |
| q41 | 0.001 | 0.033 | 0.03× |
| q42 | 0.019 | 0.045 | 0.42× |
| q43 | 0.022 | 0.052 | 0.42× |
| q44 | 0.027 | 0.057 | 0.47× |
| q45 | 0.013 | 0.043 | 0.30× |
| q46 | 0.056 | 0.081 | 0.69× |
| q47 | 0.061 | 0.075 | 0.81× |
| q48 | 0.044 | 0.082 | 0.54× |
| q49 | 0.035 | 0.072 | 0.49× |
| q50 | 0.028 | 0.058 | 0.48× |
| q51 | 0.048 | 0.088 | 0.55× |
| q52 | 0.019 | 0.046 | 0.41× |
| q53 | 0.019 | 0.042 | 0.45× |
| q54 | 0.036 | 0.041 | 0.88× |
| q55 | 0.020 | 0.045 | 0.44× |
| q56 | 0.026 | 0.050 | 0.52× |
| q57 | 0.039 | 0.058 | 0.67× |
| q58 | 0.036 | 0.052 | 0.69× |
| q59 | 0.024 | 0.071 | 0.34× |
| q60 | 0.027 | 0.057 | 0.47× |
| q61 | 0.003 | 0.056 | 0.05× |
| q62 | 0.016 | 0.045 | 0.36× |
| q63 | 0.019 | 0.042 | 0.45× |
| q64 | 0.095 | 0.126 | 0.75× |
| q65 | 0.025 | 0.073 | 0.34× |
| q66 | 0.024 | 0.057 | 0.42× |
| q67 | 0.077 | 0.110 | 0.70× |
| q68 | 0.060 | 0.080 | 0.75× |
| q69 | 0.038 | 0.056 | 0.68× |
| q70 | 0.041 | 0.074 | 0.55× |
| q71 | 0.028† | 0.052 | 0.54× |
| q72 | 0.070 | 0.077 | 0.91× |
| q73 | 0.030 | 0.049 | 0.61× |
| q74 | 0.032 | 0.100 | 0.32× |
| q75 | 0.035 | 0.075 | 0.47× |
| q76 | 0.024 | 0.055 | 0.44× |
| q77 | 0.035 | 0.067 | 0.52× |
| q78 | 0.046 | 0.089 | 0.52× |
| q79 | 0.053 | 0.077 | 0.69× |
| q80 | 0.044 | 0.081 | 0.54× |
| q81 | 0.010 | 0.044 | 0.23× |
| q82 | 0.015 | 0.039 | 0.38× |
| q83 | 0.011 | 0.040 | 0.27× |
| q84 | 0.014 | 0.047 | 0.30× |
| q85 | 0.044 | 0.068 | 0.65× |
| q86 | 0.013 | 0.044 | 0.30× |
| q87 | 0.023 | 0.053 | 0.43× |
| q88 | 0.037 | 0.066 | 0.56× |
| q89 | 0.024 | 0.049 | 0.49× |
| q90 | 0.009 | 0.036 | 0.25× |
| q91 | 0.017 | 0.041 | 0.41× |
| q92 | 0.021 | 0.048 | 0.44× |
| q93 | 0.023 | 0.052 | 0.44× |
| q94 | 0.028 | 0.053 | 0.53× |
| q95 | 0.035 | 0.056 | 0.62× |
| q96 | 0.020 | 0.041 | 0.49× |
| q97 | 0.038 | 0.051 | 0.75× |
| q98 | 0.022 | 0.053 | 0.42× |
| q99 | 0.026 | 0.047 | 0.55× |
| **total** | **3.311** | **6.324** | **0.52×** |

† Same rows as DuckDB; rows that tie in `ORDER BY` come in a different order. (q31, q71)

‡ Same rows as DuckDB; `ORDER BY ... c_preferred_cust_flag DESC` puts NULL first in qdb and last in DuckDB (q34).

## Scale 10

qdb re-run 2026-12-19 (master `0a64354`) in SQL mode at scale 10, one run per query on the
Apple M5 Pro.

All 99 queries (103 query executions) completed with status `OK`; no failures.
For q14, q23, q24 and q39, the table sums both parts before rounding.
Runner-reported totals: processing **12.403 s**, CPU **176.418 s**.
Compilation is excluded from processing: planning **0.614 s**, kernel build
**0.883 s**, JIT **45.860 s**. The runner rounds cumulative totals to
milliseconds after each query execution.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`pq10`).
The query texts are dsqgen's per-scale texts (see `benchmark/tpcds/queries/README.md`).
Answers were compared with DuckDB 2.0.1 on the same Parquet and the same query texts: 46 of 99 answers are identical and 46 differ only in the last digits of DOUBLE values (relative difference below 10^-12). q31, q34, q65, q71, q73, q77 and q78 differ as noted under the table.

| Query | qdb (s) | DuckDB (s) | qdb ÷ DuckDB |
| --- | --- | --- | --- |
| q1 | 0.037 | 0.077 | 0.48× |
| q2 | 0.054 | 0.103 | 0.52× |
| q3 | 0.045 | 0.078 | 0.58× |
| q4 | 0.538 | 0.500 | 1.08× |
| q5 | 0.107 | 0.137 | 0.78× |
| q6 | 0.042 | 0.097 | 0.43× |
| q7 | 0.109 | 0.120 | 0.91× |
| q8 | 0.071 | 0.103 | 0.69× |
| q9 | 0.325 | 0.430 | 0.76× |
| q10 | 0.082 | 0.098 | 0.84× |
| q11 | 0.329 | 0.328 | 1.00× |
| q12 | 0.024 | 0.066 | 0.36× |
| q13 | 0.179 | 0.181 | 0.99× |
| q14 | 0.594 | 0.643 | 0.92× |
| q15 | 0.018 | 0.074 | 0.24× |
| q16 | 0.054 | 0.080 | 0.67× |
| q17 | 0.113 | 0.126 | 0.90× |
| q18 | 0.095 | 0.172 | 0.55× |
| q19 | 0.085 | 0.107 | 0.79× |
| q20 | 0.021 | 0.063 | 0.33× |
| q21 | 0.031 | 0.056 | 0.55× |
| q22 | 0.220 | 0.200 | 1.10× |
| q23 | 1.136 | 1.274 | 0.89× |
| q24 | 0.165 | 0.263 | 0.63× |
| q25 | 0.111 | 0.145 | 0.77× |
| q26 | 0.048 | 0.116 | 0.41× |
| q27 | 0.114 | 0.125 | 0.91× |
| q28 | 0.337 | 0.298 | 1.13× |
| q29 | 0.092 | 0.146 | 0.63× |
| q30 | 0.055 | 0.136 | 0.40× |
| q31 | 0.082† | 0.203 | 0.40× |
| q32 | 0.032 | 0.056 | 0.57× |
| q33 | 0.075 | 0.100 | 0.75× |
| q34 | 0.076‡ | 0.098 | 0.78× |
| q35 | 0.078 | 0.146 | 0.53× |
| q36 | 0.117 | 0.272 | 0.43× |
| q37 | 0.026 | 0.057 | 0.46× |
| q38 | 0.109 | 0.151 | 0.72× |
| q39 | 0.136 | 0.242 | 0.56× |
| q40 | 0.026 | 0.069 | 0.38× |
| q41 | 0.004 | 0.044 | 0.09× |
| q42 | 0.053 | 0.078 | 0.68× |
| q43 | 0.056 | 0.087 | 0.64× |
| q44 | 0.150 | 0.080 | 1.88× |
| q45 | 0.026 | 0.085 | 0.31× |
| q46 | 0.133 | 0.198 | 0.67× |
| q47 | 0.195 | 0.172 | 1.13× |
| q48 | 0.123 | 0.158 | 0.78× |
| q49 | 0.101 | 0.171 | 0.59× |
| q50 | 0.075 | 0.118 | 0.64× |
| q51 | 0.236 | 0.383 | 0.62× |
| q52 | 0.048 | 0.080 | 0.60× |
| q53 | 0.053 | 0.077 | 0.69× |
| q54 | 0.028 | 0.064 | 0.44× |
| q55 | 0.048 | 0.079 | 0.61× |
| q56 | 0.071 | 0.092 | 0.77× |
| q57 | 0.099 | 0.121 | 0.82× |
| q58 | 0.069 | 0.107 | 0.64× |
| q59 | 0.112 | 0.148 | 0.76× |
| q60 | 0.077 | 0.124 | 0.62× |
| q61 | 0.009 | 0.118 | 0.08× |
| q62 | 0.044 | 0.068 | 0.65× |
| q63 | 0.058 | 0.078 | 0.74× |
| q64 | 0.420 | 0.291 | 1.44× |
| q65 | 0.144† | 0.171 | 0.84× |
| q66 | 0.055 | 0.103 | 0.53× |
| q67 | 0.445 | 0.568 | 0.78× |
| q68 | 0.145 | 0.162 | 0.90× |
| q69 | 0.067 | 0.113 | 0.59× |
| q70 | 0.220 | 0.147 | 1.50× |
| q71 | 0.080† | 0.125 | 0.64× |
| q72 | 0.324 | 0.204 | 1.59× |
| q73 | 0.077† | 0.088 | 0.88× |
| q74 | 0.205 | 0.249 | 0.82× |
| q75 | 0.166 | 0.308 | 0.54× |
| q76 | 0.084 | 0.139 | 0.60× |
| q77 | 0.098† | 0.188 | 0.52× |
| q78 | 0.332§ | 0.427 | 0.78× |
| q79 | 0.132 | 0.166 | 0.80× |
| q80 | 0.135 | 0.189 | 0.71× |
| q81 | 0.039 | 0.101 | 0.39× |
| q82 | 0.031 | 0.066 | 0.47× |
| q83 | 0.029 | 0.055 | 0.53× |
| q84 | 0.034 | 0.068 | 0.50× |
| q85 | 0.073 | 0.127 | 0.57× |
| q86 | 0.028 | 0.065 | 0.43× |
| q87 | 0.140 | 0.158 | 0.89× |
| q88 | 0.295 | 0.265 | 1.11× |
| q89 | 0.068 | 0.087 | 0.78× |
| q90 | 0.019 | 0.056 | 0.34× |
| q91 | 0.039 | 0.063 | 0.62× |
| q92 | 0.049 | 0.064 | 0.77× |
| q93 | 0.062 | 0.107 | 0.58× |
| q94 | 0.053 | 0.083 | 0.64× |
| q95 | 0.075 | 0.146 | 0.51× |
| q96 | 0.045 | 0.061 | 0.74× |
| q97 | 0.210 | 0.147 | 1.43× |
| q98 | 0.068 | 0.114 | 0.60× |
| q99 | 0.061 | 0.095 | 0.64× |
| **total** | **12.403** | **16.032** | **0.77×** |

† Same rows as DuckDB; rows that tie in `ORDER BY` come in a different order. (q31, q65, q71, q73, q77)

‡ Same rows as DuckDB; `ORDER BY ... c_preferred_cust_flag DESC` puts NULL first in qdb and last in DuckDB (q34).

§ q78: two rows differ in `ratio`, a quotient rounded to 2 decimals that is exactly halfway (78/80 = 0.975, 71/40 = 1.775): qdb prints 0.98 and 1.78, DuckDB 0.97 and 1.77.

## Scale 100

qdb re-run 2026-12-19 (master `0a64354`) in SQL mode at scale 100, one run per query on the
Apple M5 Pro.

All 99 queries (103 query executions), including q78 and q80, completed with
status `OK`; no failures. For q14, q23, q24 and q39, the table sums both parts
before rounding.
Runner-reported totals: processing **105.149 s**, CPU **1720.402 s**.
Compilation is excluded from processing: planning **3.196 s**, kernel build
**0.992 s**, JIT **46.284 s**. The runner rounds cumulative totals to
milliseconds after each query execution.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`pq100`).
The query texts are dsqgen's per-scale texts (see `benchmark/tpcds/queries/README.md`).
Answers were compared with DuckDB 2.0.1 on the same Parquet and the same query texts: 44 of 99 answers are identical and 49 differ only in the last digits of DOUBLE values (relative difference below 10^-12). q31, q34, q49, q65, q71 and q73 differ as noted under the table.

| Query | qdb (s) | DuckDB (s) | qdb ÷ DuckDB |
|---|---|---|---|
| q1 | 0.118 | 0.212 | 0.56× |
| q2 | 0.461 | 0.439 | 1.05× |
| q3 | 0.325 | 0.356 | 0.91× |
| q4 | 4.992 | 2.948 | 1.69× |
| q5 | 0.955 | 0.985 | 0.97× |
| q6 | 0.304 | 0.443 | 0.69× |
| q7 | 0.754 | 0.606 | 1.24× |
| q8 | 0.509 | 0.468 | 1.09× |
| q9 | 3.115 | 2.987 | 1.04× |
| q10 | 0.387 | 0.320 | 1.21× |
| q11 | 3.270 | 1.860 | 1.76× |
| q12 | 0.125 | 0.173 | 0.72× |
| q13 | 1.516 | 1.036 | 1.46× |
| q14 | 6.141 | 4.725 | 1.30× |
| q15 | 0.091 | 0.127 | 0.72× |
| q16 | 0.089 | 0.151 | 0.59× |
| q17 | 0.784 | 0.680 | 1.15× |
| q18 | 0.217 | 0.328 | 0.66× |
| q19 | 0.627 | 0.575 | 1.09× |
| q20 | 0.057 | 0.133 | 0.43× |
| q21 | 0.064 | 0.088 | 0.73× |
| q22 | 0.806 | 0.516 | 1.56× |
| q23 | 12.366 | 10.345 | 1.20× |
| q24 | 1.025 | 1.472 | 0.70× |
| q25 | 0.787 | 0.780 | 1.01× |
| q26 | 0.115 | 0.187 | 0.61× |
| q27 | 0.810 | 0.685 | 1.18× |
| q28 | 3.529 | 2.723 | 1.30× |
| q29 | 0.749 | 0.743 | 1.01× |
| q30 | 0.124 | 0.321 | 0.39× |
| q31 | 0.771† | 0.862 | 0.89× |
| q32 | 0.047 | 0.107 | 0.44× |
| q33 | 0.608 | 0.576 | 1.06× |
| q34 | 0.678‡ | 0.506 | 1.34× |
| q35 | 0.531 | 0.722 | 0.74× |
| q36 | 1.130 | 2.078 | 0.54× |
| q37 | 0.073 | 0.127 | 0.57× |
| q38 | 1.142 | 0.703 | 1.62× |
| q39 | 0.364 | 0.431 | 0.84× |
| q40 | 0.092 | 0.127 | 0.72× |
| q41 | 0.008 | 0.069 | 0.12× |
| q42 | 0.368 | 0.380 | 0.97× |
| q43 | 0.533 | 0.481 | 1.11× |
| q44 | 1.563 | 1.333 | 1.17× |
| q45 | 0.158 | 0.291 | 0.54× |
| q46 | 1.192 | 1.084 | 1.10× |
| q47 | 1.770 | 0.995 | 1.78× |
| q48 | 1.099 | 0.802 | 1.37× |
| q49 | 0.999¶ | 1.108 | 0.90× |
| q50 | 0.527 | 0.767 | 0.69× |
| q51 | 1.882 | 2.549 | 0.74× |
| q52 | 0.379 | 0.439 | 0.86× |
| q53 | 0.396 | 0.394 | 1.01× |
| q54 | 0.530 | 0.274 | 1.93× |
| q55 | 0.389 | 0.402 | 0.97× |
| q56 | 0.593 | 0.472 | 1.26× |
| q57 | 0.667 | 0.373 | 1.79× |
| q58 | 0.452 | 0.503 | 0.90× |
| q59 | 1.111 | 1.135 | 0.98× |
| q60 | 0.634 | 0.697 | 0.91× |
| q61 | 0.011 | 0.225 | 0.05× |
| q62 | 0.303 | 0.219 | 1.38× |
| q63 | 0.392 | 0.381 | 1.03× |
| q64 | 3.420 | 1.784 | 1.92× |
| q65 | 1.370‖ | 1.449 | 0.95× |
| q66 | 0.372 | 0.384 | 0.97× |
| q67 | 4.660 | 5.466 | 0.85× |
| q68 | 1.206 | 0.883 | 1.37× |
| q69 | 0.377 | 0.413 | 0.91× |
| q70 | 1.798 | 0.975 | 1.84× |
| q71 | 0.666† | 0.660 | 1.01× |
| q72 | 0.377 | 0.709 | 0.53× |
| q73 | 0.562† | 0.373 | 1.51× |
| q74 | 2.107 | 1.289 | 1.63× |
| q75 | 1.848 | 1.348 | 1.37× |
| q76 | 0.781 | 0.801 | 0.98× |
| q77 | 0.881 | 0.934 | 0.94× |
| q78 | 3.978 | 2.677 | 1.49× |
| q79 | 1.285 | 1.133 | 1.13× |
| q80 | 1.367 | 1.172 | 1.17× |
| q81 | 0.100 | 0.364 | 0.27× |
| q82 | 0.126 | 0.187 | 0.67× |
| q83 | 0.050 | 0.125 | 0.40× |
| q84 | 0.071 | 0.123 | 0.58× |
| q85 | 0.321 | 0.293 | 1.10× |
| q86 | 0.168 | 0.186 | 0.90× |
| q87 | 1.400 | 0.806 | 1.74× |
| q88 | 3.112 | 1.981 | 1.57× |
| q89 | 0.541 | 0.482 | 1.12× |
| q90 | 0.138 | 0.172 | 0.80× |
| q91 | 0.059 | 0.138 | 0.43× |
| q92 | 0.180 | 0.192 | 0.94× |
| q93 | 0.421 | 0.637 | 0.66× |
| q94 | 0.246 | 0.280 | 0.88× |
| q95 | 0.446 | 0.651 | 0.69× |
| q96 | 0.359 | 0.280 | 1.28× |
| q97 | 2.825 | 0.946 | 2.99× |
| q98 | 0.449 | 0.537 | 0.84× |
| q99 | 0.478 | 0.227 | 2.11× |
| **total** | **105.149** | **90.081** | **1.17×** |

† Same rows as DuckDB; rows that tie in `ORDER BY` come in a different order. (q31, q71, q73)

‡ Same rows as DuckDB; `ORDER BY ... c_preferred_cust_flag DESC` puts NULL first in qdb and last in DuckDB (q34).

¶ q49: 26 rows differ in `currency_rank`, by 1 to 4. qdb ranks the exact decimal quotients; DuckDB divides DOUBLE values, which splits some equal quotients. Checked in DuckDB with exact integer division for 4 items: it gives the ranks qdb prints.

‖ q65: the `LIMIT 100` cuts a group of rows that tie in `ORDER BY`; the 100th row differs.

## Distributed runs (4 nodes)

Distributed runs on a 4-node cluster were made on 2026-12-20 at scale 10. They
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
- **qdb:** `qdbd` from master `78b25a3e`, Debian packages 0.6.0-66 from
  Actions run 50622819455, one 4-node cluster, network poller epoll
  (`--net:poller=epoll`), four actor threads
  (`--actors:threads=4`), extent memory allocator
  (`--memory:allocator=extent`). Queries are the `benchmark/tpcds` templates
  with the SF10 parameters. qdb runs the original TPC-DS SQL. This run used
  the scale-1 query texts at every scale, as before #1162.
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
  ClickHouse `clickhouse-client --time`. Each query value is the mean of two
  passes, each the best of 3 hot runs after 1 cold run; the page cache is
  dropped before the cold run. Loading into MergeTree (about 96 s for SF10, plus `OPTIMIZE TABLE ... FINAL`),
  planning, JIT compilation and wall time are excluded. Totals are the sums
  of the per-query values. Ratios use the rounded values shown.

### Scale 10

103 query executions (99 queries; q14, q23, q24 and q39 have two parts, shown
separately). qdb completed all of them; ClickHouse completed 102. 98 of 103
qdb answers match DuckDB 2.0.1 on the same Parquet and rendered queries; q31,
q65, q71, q77 and q78 differ as noted under the table. Peak `qdbd` RSS per
node: 1.7-1.9 GiB.

| Query | qdb (s) | ClickHouse (s) | qdb ÷ ClickHouse |
| --- | --- | --- | --- |
| q01\* | 0.104 | 0.227 | 0.46× |
| q02 | 0.234 | 0.633 | 0.37× |
| q03 | 0.145 | 0.196 | 0.74× |
| q04 | 2.484 | 5.180 | 0.48× |
| q05 | 0.389 | 0.947 | 0.41× |
| q06\* | 0.139 | 0.391 | 0.36× |
| q07 | 0.338 | 0.257 | 1.32× |
| q08 | 0.230 | 0.123 | 1.87× |
| q09 | 1.200 | 0.754 | 1.59× |
| q10\* | 0.179 | 0.232 | 0.77× |
| q11\* | 1.559 | 4.580 | 0.34× |
| q12 | 0.042 | 0.060 | 0.70× |
| q13 | 0.662 | 0.424 | 1.56× |
| q14_1 | 1.415 | 3.101 | 0.46× |
| q14_2 | 1.528 | 2.145 | 0.71× |
| q15 | 0.041 | 0.111 | 0.37× |
| q16\* | 0.103 | 0.603 | 0.17× |
| q17 | 0.319 | 0.273 | 1.17× |
| q18 | 0.210 | 0.317 | 0.66× |
| q19 | 0.258 | 0.556 | 0.46× |
| q20 | 0.031 | 0.074 | 0.42× |
| q21 | 0.128 | 0.178 | 0.72× |
| q22 | 1.190 | 0.868 | 1.37× |
| q23_1 | 2.541 | 8.211 | 0.31× |
| q23_2 | 2.632 | 7.984 | 0.33× |
| q24_1 | 0.231 | 0.478 | 0.48× |
| q24_2 | 0.226 | 0.477 | 0.47× |
| q25 | 0.361 | 0.267 | 1.35× |
| q26 | 0.081 | 0.151 | 0.54× |
| q27 | 0.349 | 0.264 | 1.32× |
| q28 | 1.409 | 0.555 | 2.54× |
| q29 | 0.314 | 0.295 | 1.06× |
| q30\* | 0.087 | 0.163 | 0.53× |
| q31\* | 0.382† | 3.743 | 0.10× |
| q32\* | 0.042 | 0.095 | 0.44× |
| q33 | 0.259 | 0.238 | 1.09× |
| q34 | 0.292 | 0.220 | 1.33× |
| q35\* | 0.282 | 0.279 | 1.01× |
| q36 | 0.419 | 0.188 | 2.23× |
| q37 | 0.063 | 0.653 | 0.10× |
| q38 | 0.517 | 1.114 | 0.46× |
| q39_1 | 0.221 | 2.732 | 0.08× |
| q39_2 | 0.230 | 2.644 | 0.09× |
| q40 | 0.060 | 0.088 | 0.68× |
| q41 | 0.009 | 0.031 | 0.29× |
| q42 | 0.159 | 0.286 | 0.56× |
| q43 | 0.246 | 1.009 | 0.24× |
| q44 | 0.569 | 0.241 | 2.36× |
| q45 | 0.067 | 0.093 | 0.72× |
| q46 | 0.548 | 0.329 | 1.67× |
| q47\* | 1.026 | 5.746 | 0.18× |
| q48 | 0.496 | 0.338 | 1.47× |
| q49 | 0.421 | 0.348 | 1.21× |
| q50 | 0.231 | 0.221 | 1.05× |
| q51 | 0.879 | 3.380 | 0.26× |
| q52 | 0.160 | 0.268 | 0.60× |
| q53 | 0.182 | 0.530 | 0.34× |
| q54 | 0.063 | 0.718 | 0.09× |
| q55 | 0.167 | 0.270 | 0.62× |
| q56 | 0.253 | 0.221 | 1.14× |
| q57\* | 0.452 | 5.246 | 0.09× |
| q58\* | 0.184 | 0.150 | 1.23× |
| q59 | 0.486 | 1.091 | 0.45× |
| q60 | 0.272 | 0.249 | 1.09× |
| q61 | 0.017 | 0.054 | 0.31× |
| q62 | 0.137 | 0.097 | 1.41× |
| q63 | 0.180 | 0.559 | 0.32× |
| q64 | 1.625 | 0.672 | 2.42× |
| q65 | 0.658† | 1.269 | 0.52× |
| q66\* | 0.246 | 0.222 | 1.11× |
| q67 | 1.745 | 11.417 | 0.15× |
| q68 | 0.497 | 0.335 | 1.48× |
| q69\* | 0.181 | 0.217 | 0.83× |
| q70 | 0.835 | 0.366 | 2.28× |
| q71 | 0.276† | 0.184 | 1.50× |
| q72 | 1.401 | `MEMORY_LIMIT_EXCEEDED`‡ | - |
| q73 | 0.254 | 0.215 | 1.18× |
| q74 | 1.033 | 3.311 | 0.31× |
| q75\* | 0.725 | 1.573 | 0.46× |
| q76 | 0.316 | 0.223 | 1.42× |
| q77 | 0.368† | 0.241 | 1.53× |
| q78 | 1.570§ | 6.983 | 0.22× |
| q79 | 0.518 | 0.372 | 1.39× |
| q80 | 0.579 | 0.383 | 1.51× |
| q81\* | 0.075 | 0.164 | 0.46× |
| q82 | 0.091 | 0.816 | 0.11× |
| q83 | 0.036 | 0.089 | 0.40× |
| q84 | 0.052 | 0.115 | 0.45× |
| q85 | 0.197 | 0.324 | 0.61× |
| q86 | 0.079 | 0.068 | 1.16× |
| q87 | 0.599 | 1.206 | 0.50× |
| q88 | 1.303 | 0.763 | 1.71× |
| q89 | 0.247 | 8.104 | 0.03× |
| q90 | 0.053 | 0.084 | 0.63× |
| q91 | 0.054 | 0.093 | 0.58× |
| q92\* | 0.074 | 0.081 | 0.91× |
| q93 | 0.191 | 0.466 | 0.41× |
| q94\* | 0.098 | 0.281 | 0.35× |
| q95 | 0.175 | 3.768 | 0.05× |
| q96 | 0.168 | 0.093 | 1.81× |
| q97 | 1.019 | 1.199 | 0.85× |
| q98 | 0.191 | 0.105 | 1.82× |
| q99 | 0.256 | 0.164 | 1.56× |
| **total (102 queries)** | **47.51** | **120.51** | **0.39×** |

The total covers the 102 queries both systems completed (q72 excluded); qdb
over all 103 executions: 48.92 s.

\* Rewritten for ClickHouse; qdb runs the original SQL.

† Same rows as DuckDB; rows that tie in `ORDER BY` come in a different order.

‡ ClickHouse failed q72 with `MEMORY_LIMIT_EXCEEDED` (server limit 5.89 GiB)
while broadcasting `inventory` under `distributed_product_mode=global`.

§ Two rows differ in `ratio`, a quotient rounded to 2 decimals that is exactly
halfway (78/80 = 0.975, 71/40 = 1.775): qdb prints 0.98 and 1.78, DuckDB 0.97
and 1.77.

## Distributed runs, TPDE (1, 2 and 4 × CCX53)

Runs on 1, 2 and 4 Hetzner CCX53 nodes were made on 2026-12-19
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
- **qdb:** `qdbd` from master `00539211`, Debian packages 0.6.0-65 from
  Actions run 50535298934, flags `--kernel:backend=tpde --actors:threads=4
  --memory:allocator=extent` (kernels built by TPDE, four actor threads,
  extent memory allocator). The plan width is
  nodes × 32. The 1-node runs use the same `qdbd` cluster with one node.
  Queries are the `benchmark/tpcds` templates; qdb runs the original TPC-DS SQL. This run used the
  scale-1 query texts at every scale, as before #1162.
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
table. Peak `qdbd` RSS per node: 28.2 GiB on 1 node, 23.3 GiB on 2, 18.2 GiB
on 4; the extent allocator does not return memory to the system.

| Query | 1 node (s) | 2 nodes (s) | 4 nodes (s) | 1 node ÷ 4 nodes |
| --- | --- | --- | --- | --- |
| q01 | 0.308 | 0.326 | 0.491 | 0.63× |
| q02 | 2.157 | 1.176 | 0.741 | 2.91× |
| q03 | 0.474 | 0.281 | 0.240 | 1.97× |
| q04 | 11.330 | 12.108 | 11.248 | 1.01× |
| q05 | 1.313 | 0.824 | 0.597 | 2.20× |
| q06 | 0.589 | 0.437 | 0.403 | 1.46× |
| q07 | 1.001 | 0.663 | 0.525 | 1.91× |
| q08 | 1.075 | 0.531 | 0.574 | 1.87× |
| q09 | 9.130 | 4.978 | 2.536 | 3.60× |
| q10 | 0.746 | 0.405 | 0.362 | 2.06× |
| q11 | 7.136 | 7.115 | 7.213 | 0.99× |
| q12 | 0.202 | 0.117 | 0.197 | 1.03× |
| q13 | 5.160 | 3.055 | 2.208 | 2.34× |
| q14_1 | 7.795 | 5.527 | 4.783 | 1.63× |
| q14_2 | 8.304 | 5.169 | 4.603 | 1.80× |
| q15 | 0.539 | 0.490 | 0.553 | 0.97× |
| q16 | 0.197 | 0.169 | 0.283 | 0.70× |
| q17 | 1.173 | 0.671 | 0.473 | 2.48× |
| q18 | 0.501 | 0.332 | 0.434 | 1.15× |
| q19 | 0.874 | 0.525 | 0.413 | 2.12× |
| q20 | 0.125 | 0.097 | 0.185 | 0.68× |
| q21 | 0.359 | 0.352 | 0.432 | 0.83× |
| q22 | 2.013 | 1.136 | 0.990 | 2.03× |
| q23_1 | 14.972 | 8.334 | 7.001 | 2.14× |
| q23_2 | 15.146 | 8.274 | 7.407 | 2.04× |
| q24_1 | 0.858 | 0.560 | 0.540 | 1.59× |
| q24_2 | 0.849 | 0.557 | 0.532 | 1.60× |
| q25 | 1.087 | 0.624 | 0.449 | 2.42× |
| q26 | 0.198 | 0.176 | 0.471 | 0.42× |
| q27 | 1.025 | 0.655 | 0.650 | 1.58× |
| q28 | 16.007 | 8.559 | 4.321 | 3.70× |
| q29 | 1.077 | 0.612 | 0.452 | 2.38× |
| q30 | 0.244 | 0.225 | 0.412 | 0.59× |
| q31† | 1.525 | 0.878 | 0.795 | 1.92× |
| q32 | 0.112 | 0.098 | 0.192 | 0.58× |
| q33 | 0.881 | 0.480 | 0.340 | 2.59× |
| q34 | 1.136 | 0.750 | 0.726 | 1.56× |
| q35 | 1.193 | 0.720 | 0.626 | 1.91× |
| q36 | 1.269 | 0.824 | 0.693 | 1.83× |
| q37 | 0.189 | 0.137 | 0.188 | 1.01× |
| q38 | 2.819 | 2.201 | 2.121 | 1.33× |
| q39_1 | 0.572 | 0.478 | 0.800 | 0.71× |
| q39_2 | 0.614 | 0.475 | 0.811 | 0.76× |
| q40 | 0.274 | 0.202 | 0.205 | 1.34× |
| q41 | 0.197 | 0.194 | 0.186 | 1.06× |
| q42 | 0.538 | 0.299 | 0.249 | 2.16× |
| q43 | 1.816 | 1.124 | 1.056 | 1.72× |
| q44¶ | 2.541 | 1.282 | 0.727 | 3.50× |
| q45 | 0.702 | 0.626 | 0.841 | 0.83× |
| q46 | 1.827 | 1.200 | 0.882 | 2.07× |
| q47 | 3.994 | 4.031 | 3.678 | 1.09× |
| q48 | 4.933 | 3.038 | 2.189 | 2.25× |
| q49 | 1.903 | 1.046 | 0.593 | 3.21× |
| q50 | 0.806 | 0.499 | 0.497 | 1.62× |
| q51 | 5.319 | 3.093 | 2.194 | 2.42× |
| q52 | 0.542 | 0.299 | 0.252 | 2.15× |
| q53 | 0.644 | 0.380 | 0.291 | 2.21× |
| q54 | 0.819 | 0.517 | 0.510 | 1.61× |
| q55 | 0.590 | 0.333 | 0.242 | 2.44× |
| q56 | 0.817 | 0.447 | 0.318 | 2.57× |
| q57 | 1.876 | 1.987 | 1.886 | 0.99× |
| q58 | 0.660 | 0.369 | 0.280 | 2.36× |
| q59 | 3.482 | 1.872 | 1.106 | 3.15× |
| q60 | 0.942 | 0.511 | 0.359 | 2.62× |
| q61 | 0.047 | 0.055 | 0.121 | 0.39× |
| q62 | 0.948 | 0.838 | 0.914 | 1.04× |
| q63 | 0.644 | 0.377 | 0.289 | 2.23× |
| q64 | 6.846 | 8.086 | 7.889 | 0.87× |
| q65§ | 3.026 | 1.813 | 1.863 | 1.62× |
| q66 | 0.875 | 0.846 | 2.403 | 0.36× |
| q67 | 10.620 | 7.253 | 5.111 | 2.08× |
| q68 | 1.443 | 0.893 | 0.714 | 2.02× |
| q69 | 0.715 | 0.410 | 0.347 | 2.06× |
| q70 | 4.772 | 3.605 | 4.049 | 1.18× |
| q71‡ | 0.897 | 0.513 | 0.376 | 2.39× |
| q72 | 0.884 | 0.708 | 0.629 | 1.41× |
| q73† | 0.819 | 0.490 | 0.379 | 2.16× |
| q74 | 4.708 | 4.643 | 4.804 | 0.98× |
| q75 | 3.151 | 2.015 | 1.836 | 1.72× |
| q76 | 1.151 | 0.654 | 0.419 | 2.75× |
| q77† | 1.127 | 0.628 | 0.401 | 2.81× |
| q78 | 8.345 | 8.712 | 7.936 | 1.05× |
| q79 | 1.740 | 1.224 | 1.121 | 1.55× |
| q80 | 1.811 | 1.046 | 0.817 | 2.22× |
| q81 | 0.265 | 0.242 | 0.520 | 0.51× |
| q82 | 0.353 | 0.241 | 0.289 | 1.22× |
| q83 | 0.088 | 0.085 | 0.151 | 0.58× |
| q84 | 0.174 | 0.178 | 0.301 | 0.58× |
| q85 | 1.822 | 1.382 | 1.715 | 1.06× |
| q86 | 0.405 | 0.248 | 0.223 | 1.82× |
| q87 | 3.081 | 2.107 | 1.844 | 1.67× |
| q88 | 4.790 | 2.543 | 1.471 | 3.26× |
| q89 | 1.010 | 0.673 | 0.537 | 1.88× |
| q90 | 0.235 | 0.138 | 0.121 | 1.94× |
| q91 | 0.232 | 0.287 | 0.358 | 0.65× |
| q92 | 0.269 | 0.169 | 0.260 | 1.03× |
| q93 | 0.648 | 0.398 | 0.379 | 1.71× |
| q94 | 0.384 | 0.259 | 0.375 | 1.02× |
| q95 | 0.904 | 0.909 | 0.857 | 1.05× |
| q96 | 0.564 | 0.324 | 0.251 | 2.25× |
| q97 | 5.662 | 2.688 | 1.844 | 3.07× |
| q98 | 0.672 | 0.396 | 0.353 | 1.90× |
| q99 | 1.710 | 1.592 | 1.547 | 1.11× |
| **total** | **237.33** | **165.12** | **144.37** | **1.64×** |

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
