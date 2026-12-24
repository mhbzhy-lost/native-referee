# mde 三端 SDK 打包与接入指南（Phase 2D）

本仓库自带三端交叉编译脚本，输出物全部位于 `--out` 指定目录（默认 `/tmp/mde-dist`），均从源码构建并自校验：
架构正确、导出符号符合预期、且 `0` 个 `JS_*` / `_JS_*` 符号（内置 JavaScript 运行时永远不编入，宿主通过 host bridge 注入自己的运行时）。

| 平台 | 脚本 | 产物 | 校验 |
|---|---|---|---|
| iOS | `packaging/build-ios-xcframework.sh --out <dir> [--deployment-target 15.0]` | `MdeDynamicEngine.xcframework`（ios-arm64 + ios-arm64-simulator）+ `MdeDynamicEngine.podspec` | `lipo -info` 两切片均 arm64、`_mde_*` 导出 > 0、`JS_*` = 0 |
| Android | `packaging/build-android-ndk.sh --out <dir> [--ndk <dir>] [--abi arm64-v8a] [--api 24]` | `mde-android/`：`libs/arm64-v8a/libmdenative.so` + `mde-android.jar` + `build.gradle` | AArch64 ELF、`Java_mde_NativeEngine_*` 导出、`JS_*` = 0、泄漏 `_Z*` = 0、`javac -Werror` |
| HarmonyOS | `packaging/build-harmony-har.sh --out <dir> [--sdk <openharmony dir>] [--abi arm64-v8a]` | `mde-harmony/`：`libs/arm64-v8a/libmdenative.so` + ArkTS 门面 + `.d.ts` + `oh-package.json5` | AArch64 ELF、`napi_module_register` 动态引用、`JS_*` = 0、HAR 目录完整 |

一键全量：`packaging/build-all.sh --out /tmp/mde-dist`（`--only ios|android|harmony` 单平台；`--skip-missing` 缺工具链时标记 SKIP）。

## 1. iOS

```bash
packaging/build-ios-xcframework.sh --out /tmp/mde-dist
```

接入：把 `MdeDynamicEngine.xcframework` 拖入工程（Embed & Sign），`-Iplatforms/ios/include` 已随 xcframework 的 `Headers/` 提供，Swift 侧 `import MdeDynamicEngine`（module map 同时导出 `MdeC`）。CocoaPods 用户先运行上方打包脚本生成 `MdeDynamicEngine.xcframework` 与同目录的 `MdeDynamicEngine.podspec`，再引用产物目录（`pod 'MdeDynamicEngine', :path => '/tmp/mde-dist'`）。部署目标 `15.0` 与 `spec/dependencies.json` 一致。

```swift
let engine = try MdeDynamicEngine(config: [:])
let reason: String = engine.lastFallbackReason             // Phase 2C-1
try engine.triggerBackgroundRefresh(force: true)           // 非 0 状态抛 MdeEngineError
```

## 2. Android

```bash
packaging/build-android-ndk.sh --out /tmp/mde-dist
```

NDK 自动发现同时校验 `source.properties` 与 `build/cmake/android.toolchain.cmake`，损坏或空目录（如中断的 SDK Manager 下载）会被跳过。接入：将 `mde-android/libs/arm64-v8a/libmdenative.so` 放入模块 `jniLibs/arm64-v8a/`，`mde-android.jar` 作为 `implementation files(...)` 依赖；或直接把 `platforms/android/` 作为 library module（`sourceSets.main.java.srcDirs = ['java']`，AGP 8 `namespace 'mde'`）。Java 门面保持 ProGuard 友好（`consumer-rules.pro`）。

```java
NativeEngine.loadNativeLibrary();                              // 等价于 System.loadLibrary("mdenative")
MdeDynamicEngine engine = new MdeDynamicEngine("{}");
String reason = engine.lastFallbackReason();                   // 抛 MdeException 当 status != 0
int status = engine.triggerBackgroundRefresh(true);
```

## 3. HarmonyOS

```bash
packaging/build-harmony-har.sh --out /tmp/mde-dist      # 或 --sdk /path/to/openharmony
```

`libmdenative.so` 通过 `static napi_module`（`nm_modname = "mdenative"`）+ 构造函数调用 `napi_module_register` 自注册，运行时 `import native from 'libmdenative.so'` 即得到 `Index.d.ts` 声明的全部 30 个函数。接入：把 `mde-harmony/` 作为 HAR 模块放入工程（`oh-package.json5` 名称 `@mde/dynamic-engine`，`compatibleSdkVersion: 12`），或手动拷贝 `libs/arm64-v8a/libmdenative.so` 到模块 `libs/arm64-v8a/` 并把 `ets/MdeDynamicEngine.ets` + `types/libmdenative/Index.d.ts` 一并放入。

```ts
import { MdeDynamicEngine } from '@mde/dynamic-engine';
const engine = new MdeDynamicEngine('{}');
const reason: string = engine.lastFallbackReason();
const status: number = engine.triggerBackgroundRefresh(true);
```

## 4. Phase 3A 生产接入要点

1. **未绑定运行时快速失败（`MDE_WITH_BUILTIN_QUICKJS=0`）**：
   - 未通过 `mde_engine_handle_set_js_runtime_port(handle, &port)` 注入真实 JS 运行时（或调用 `set_js_runtime_port(NULL)` 解绑）时，引擎处于 `runtime_bound == false`、`is_ready == 0` 状态，任何 `evalScript` / `invokeSync` / `invokeAsync` 都在下载产物**之前**直接返回 `MDE_ERR_NOT_READY (4)` 且 `lastFallbackReason == "no_js_runtime_bound"`。
   - 三端门面均已暴露 `nativeHandle`（iOS `engine.nativeHandle` / Android `engine.nativeHandle()` / HarmonyOS `engine.nativeHandle()`），供宿主 C/C++ 胶水层注入运行时端口；HarmonyOS `libmdenative.so` 已通过 `mde_exports.map` 显式动态导出 `mde_napi_module_init` 及全部 56 个公有 `mde_*` 符号（`mde_test_*` 与 `mde_napi_register_exports` 保持 `local`）。
2. **有界销毁超时（`destroy_join_timeout_ms`）与进程退出注意事项**：
   - 推荐移动端宿主配置 `"destroy_join_timeout_ms": 2000`（默认 `0` 表示旧版无界等待）。若 JS 运行时无中断钩子（如 Apple `JavaScriptCore`）且脚本陷入死循环，`destroy` 超时后会清空 `host_port`/`catalog_port`、向已绑定的 C99 observability port 发送 `engine.destroy.actor_wedged` 后解绑、静音全部回调（零 UAF）、`detach()` 后台线程并返回 `MDE_ERR_TIMEOUT (6)`。
   - 注意：被 `detach()` 的死循环 Actor 线程若在进程退出时仍在运行，可能访问全局静态对象（如句柄表互斥锁 `g_handle_mu`），仅作为崩溃保护兜底，生产运行时仍强烈建议实现 `set_deadline`。
3. **双工泵观测通道（`MDE_PUMP_OBSERVABILITY = 7`）与参考调度循环**：
   - 观测泵独立于 `host`/`catalog` 通道开关，永不阻塞 Actor、不分配 `req_id`、队列满时仅丢弃观测消息（绝不挤掉 `MDE_PUMP_CALL_EVENT`），禁用 `host` 通道时仍保留已入队观测消息。
   - iOS：`engine.onObservabilityEvent` + `engine.enableObservabilityPump(true)` + `engine.startPumpLoop(pollTimeoutMs:)` / `stopPumpLoop()`（串行 `DispatchQueue` + `weak self`）。
   - Android：`engine.setObservabilityListener(...)` + `engine.enableObservabilityPump(true)` + `engine.startPumpLoop(pollTimeoutMs)` / `stopPumpLoop()`（守护线程，`close()` 避免 self-join）。
   - HarmonyOS：Worker 中使用非拥有 `MdeDynamicEngine.attachHandle(handle)`（`close()` 不销毁父句柄），并遵循 **Worker 独占泵契约**（父线程不得并发调用 `pumpEnable`/`pumpPoll`），通过 `setObservabilityHandler` + `enableObservabilityPump(true)` + `runPumpStep`/`runPumpLoop` 驱动。
4. **真机前验证命令**：
   - `./scripts/smoke-jsc-e2e.sh`：用 `MDE_WITH_BUILTIN_QUICKJS=0` 编译全部 `core/src/*.cpp` 与真实 `JavaScriptCore` 适配器（含 CJS/UMD、Promise `.then`、反向 `__mde_host_sync` 泵往返、观测事件及死循环 `destroy_join_timeout_ms` 子进程验证），校验 Mach-O 零 `JS_*` 符号且 ASan 零泄漏。
   - `./scripts/run-tsan-concurrency.sh`：在 `-fsanitize=thread` 下跑通全部 8 个核心/并发测试目标。

## 5. 门面一致性由裁判保证

`slot_04_host_facades` 在 `verify-fast` / `verify-gate` 中校验三端门面与 `Index.d.ts` / `NativeEngine.java` 的名字与元数一致，因此任何脚本产物中的导出都与源码门面逐一对应；修改门面后务必运行 `./harness/verify-gate.sh --base main --no-selftest`。
