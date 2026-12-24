# native-referee

Independent, read-only RL-isomorphic verification engine for C++20 / C99 ABI / iOS / Android / HarmonyOS repositories.

## Commands

- `./bin/doctor --repo-root <repo> [--host-profile {macos-full,linux-ci}] [--json]`
- `./bin/verify-fast --repo-root <repo> [--host-profile {macos-full,linux-ci}] [--no-cache] [--filter <sub_str>]`
- `./bin/verify-gate --repo-root <repo> [--host-profile {macos-full,linux-ci}] [--base <ref>]`
- `./bin/calibrate --repo-root <repo> ...`
- `./bin/verify-harness` — self-verifies the kernel lock/purity, slot protocol, ast-grep rule tests, and all migrated selftests against `fixtures/sample_repo/`.
- `./bin/init <target_dir> --name <pkg> --prefix <abi_prefix>` — generates a white-box Copy-in project skeleton.

## Protocol Notes

Generated projects keep the referee protocol constants (`[MDE_TEST_STATS]`, `MDE_CHECK`, `mde_check.h`) while parameterizing project-specific names (`public_header_dir`, `api_header`, `abi_version_macro`, `compat_src_dir`, `tag_prefix`, `facades`) in `spec/architecture.json["project"]`.
