// HarmonyOS NAPI module export table (Spec §2.3): the single place that binds the JS property names of
// 'libmdenative.so' to the stateless mde_napi_* exports. No engine state lives here -- the JS side owns the
// numeric handle -- so the table can be registered once per module load and re-registered idempotently.
#include <napi/native_api.h>

extern "C" {
napi_value mde_napi_engine_create(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_destroy(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_apply_catalog_json(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_clear_catalog(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_is_ready(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_has_ability(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_invoke_sync(napi_env env, napi_callback_info info);
// Phase 2B: uint64-handle wrappers + Core Duplex Pump (mde_harmony_handle_napi.cpp / mde_harmony_pump_napi.cpp).
napi_value mde_napi_handle_create(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_destroy(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_apply_catalog_json(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_clear_catalog(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_is_ready(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_has_ability(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_invoke_sync(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_is_ability_callable(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_loaded_version(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_last_fallback_code(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_last_fallback_reason(napi_env env, napi_callback_info info);       // Phase 2D
napi_value mde_napi_handle_trigger_background_refresh(napi_env env, napi_callback_info info);  // Phase 2D
napi_value mde_napi_async_invoke_async(napi_env env, napi_callback_info info);
napi_value mde_napi_async_cancel_call(napi_env env, napi_callback_info info);
napi_value mde_napi_async_eval_script(napi_env env, napi_callback_info info);
napi_value mde_napi_async_sync_catalog(napi_env env, napi_callback_info info);
napi_value mde_napi_pump_enable(napi_env env, napi_callback_info info);
napi_value mde_napi_pump_enable_observability(napi_env env, napi_callback_info info);
napi_value mde_napi_pump_poll(napi_env env, napi_callback_info info);
napi_value mde_napi_pump_reply_host(napi_env env, napi_callback_info info);
napi_value mde_napi_pump_reply_catalog(napi_env env, napi_callback_info info);
napi_value mde_napi_pump_reply_artifact(napi_env env, napi_callback_info info);
}
// Defined with C++ linkage in mde_harmony_napi.cpp (Phase 2A Task 5).
napi_value mde_napi_envelope_echo_cb(napi_env env, napi_callback_info info);

namespace {

// Property names are mirrored verbatim by platforms/harmony/types/libmdenative/Index.d.ts and consumed by
// platforms/harmony/ets/MdeDynamicEngine.ets; the slot_04_host_facades referee checks the three stay aligned.
constexpr napi_property_descriptor k_exports[] = {
    {.utf8name = "envelopeEcho",     .method = mde_napi_envelope_echo_cb,          .attributes = napi_default},
    {.utf8name = "createEngine",     .method = mde_napi_engine_create,             .attributes = napi_default},
    {.utf8name = "destroyEngine",    .method = mde_napi_engine_destroy,            .attributes = napi_default},
    {.utf8name = "applyCatalogJson", .method = mde_napi_engine_apply_catalog_json, .attributes = napi_default},
    {.utf8name = "clearCatalog",     .method = mde_napi_engine_clear_catalog,      .attributes = napi_default},
    {.utf8name = "isReady",          .method = mde_napi_engine_is_ready,           .attributes = napi_default},
    {.utf8name = "hasAbility",       .method = mde_napi_engine_has_ability,        .attributes = napi_default},
    {.utf8name = "invokeSync",       .method = mde_napi_engine_invoke_sync,        .attributes = napi_default},
    {.utf8name = "createEngineHandle",           .method = mde_napi_handle_create,              .attributes = napi_default},
    {.utf8name = "destroyEngineHandle",          .method = mde_napi_handle_destroy,             .attributes = napi_default},
    {.utf8name = "applyCatalogJsonHandle",       .method = mde_napi_handle_apply_catalog_json,  .attributes = napi_default},
    {.utf8name = "clearCatalogHandle",           .method = mde_napi_handle_clear_catalog,       .attributes = napi_default},
    {.utf8name = "isReadyHandle",                .method = mde_napi_handle_is_ready,            .attributes = napi_default},
    {.utf8name = "hasAbilityHandle",             .method = mde_napi_handle_has_ability,         .attributes = napi_default},
    {.utf8name = "invokeSyncHandle",             .method = mde_napi_handle_invoke_sync,         .attributes = napi_default},
    {.utf8name = "isAbilityCallable",            .method = mde_napi_handle_is_ability_callable, .attributes = napi_default},
    {.utf8name = "loadedVersion",                .method = mde_napi_handle_loaded_version,      .attributes = napi_default},
    {.utf8name = "lastFallbackCode",             .method = mde_napi_handle_last_fallback_code,  .attributes = napi_default},
    {.utf8name = "lastFallbackReason",           .method = mde_napi_handle_last_fallback_reason, .attributes = napi_default},
    {.utf8name = "triggerBackgroundRefresh",     .method = mde_napi_handle_trigger_background_refresh, .attributes = napi_default},
    {.utf8name = "invokeAsync",                  .method = mde_napi_async_invoke_async,         .attributes = napi_default},
    {.utf8name = "cancelCall",                   .method = mde_napi_async_cancel_call,          .attributes = napi_default},
    {.utf8name = "evalScript",                   .method = mde_napi_async_eval_script,          .attributes = napi_default},
    {.utf8name = "syncCatalog",                  .method = mde_napi_async_sync_catalog,         .attributes = napi_default},
    {.utf8name = "pumpEnable",                   .method = mde_napi_pump_enable,                .attributes = napi_default},
    {.utf8name = "pumpEnableObservability",      .method = mde_napi_pump_enable_observability,  .attributes = napi_default},
    {.utf8name = "pumpPoll",                     .method = mde_napi_pump_poll,                  .attributes = napi_default},
    {.utf8name = "pumpReplyHost",                .method = mde_napi_pump_reply_host,            .attributes = napi_default},
    {.utf8name = "pumpReplyCatalog",             .method = mde_napi_pump_reply_catalog,         .attributes = napi_default},
    {.utf8name = "pumpReplyArtifact",            .method = mde_napi_pump_reply_artifact,       .attributes = napi_default},
};
constexpr size_t k_export_count = sizeof(k_exports) / sizeof(k_exports[0]);

} // namespace

extern "C" napi_status mde_napi_register_exports(napi_env env, napi_value exports) {
    return napi_define_properties(env, exports, k_export_count, k_exports);
}

// Phase 2D: the loadable-module entry. The runtime loads 'libmdenative.so' for `import native from
// 'libmdenative.so'`, reads this descriptor and calls nm_register_func once per module instance.
extern "C" napi_value mde_napi_module_init(napi_env env, napi_value exports) {
    return mde_napi_register_exports(env, exports) == napi_ok ? exports : nullptr;
}

namespace {
napi_module k_mdenative_module = {
    .nm_version = NAPI_MODULE_VERSION,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = mde_napi_module_init,
    .nm_modname = "mdenative",
    .nm_priv = nullptr,
    .reserved = {nullptr},
};

__attribute__((constructor)) void mde_napi_register_module() { napi_module_register(&k_mdenative_module); }
}  // namespace
