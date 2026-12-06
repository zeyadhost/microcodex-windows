## Footprint

`working tree` on MSYS_NT-10.0-20348 x86_64. Peak RSS is the largest of 3 runs against the mock server.

| Measure | Budget | Base | This build | Change | Result |
|---|---|---|---|---|---|
| Executable (stripped) | 1024.0 KiB | – | 651.5 KiB | – | ✅ |
| Peak RSS: default-model | 16.00 MiB | – | 9.82 MiB | – | ✅ |
| Peak RSS: tool-finish-order | 16.00 MiB | – | 9.88 MiB | – | ✅ |

Within budget. Budgets and the 5% growth limit are set at the top of `tests/footprint.sh`.
