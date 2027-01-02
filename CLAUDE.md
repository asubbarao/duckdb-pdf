# duckdb-pdf: agent notes

Before every commit that touches `src/`, `test/` or `CMakeLists.txt`, run `make format-ci`. It formats
with the exact tools the Code Quality check uses (clang-format 11.0.1, black 24, cmake-format, through
uv) and needs only the `duckdb` submodule, no build. `make format-fix` uses whatever clang-format is on
PATH, which wraps differently. `make format-ci-check` is the check GitHub runs.

Code must also compile on Windows, which only hand-started runs build. Windows headers define `small`,
`near`, `far`, `min`, `max`, `ERROR` and `interface` as macros, so never use these as names.

Before adding or deleting a test, read `test/GARDENING.md`: what a test must do, how to check that it can
fail (`test/mutants/`), and the log to extend when one is deleted.
