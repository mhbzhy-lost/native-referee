# __PKG_NAME__ Agent Guide

## Verification Commands
- `doctor` (run via native-referee)
- `verify-fast` (run via native-referee)
- `verify-gate` (run via native-referee)

## Repository Zones
- `core/` — C++20 core implementation
- `include/` — pure C99 public ABI header
- `tests/` — core & adapter tests (`MDE_CHECK` + `tests/include/mde_check.h`)
- `spec/` — architecture & dependency contracts
- `rules/` — ast-grep static rules
- `rule_tests/` — paired ast-grep rule tests
