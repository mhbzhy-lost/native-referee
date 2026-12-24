// Actor-thread module staging, JS evaluation envelope, context reload, and snapshot application
// split from engine_actor.cpp.
#include "engine_internal.hpp"

#include <cstring>

namespace {

using mini_json::Value;

std::string dump_error(mde_status_t status, const std::string& message) {
    return mini_json::dump(mde::make_error(status, message, Value(nullptr)));
}

}  // namespace

// Evaluates `script` on the Actor under `module_key` through the engine's envelope policy. Actor only.
mde_status_t mde_engine::eval_module(const std::string& module_key, const std::string& script, std::string* error) {
    if (js.eval_script == nullptr) {
        *error = "runtime has no eval_script";
        return MDE_ERR_INTERNAL;
    }
    mde_buffer_t error_buf{};
    mde_status_t status = MDE_ERR_INTERNAL;
    // Runtime-agnostic envelope: "ability:*" scripts are scoped lexically; base and other keys verbatim.
    std::string eval_source = script;
    if (mde::is_ability_module_key(module_key.c_str())) {
        eval_source = compat_bundle_shim
                          ? mde::wrap_ability_script_compat(module_key.substr(std::strlen(mde::kAbilityModulePrefix)), script)
                          : mde::wrap_ability_script(script);
    }
    try {
        status = js.eval_script(js.ctx, module_key.c_str(), eval_source.data(), eval_source.size(), &error_buf);
    } catch (...) {
        status = MDE_ERR_INTERNAL;
    }
    if (error_buf.data != nullptr) {
        error->assign(error_buf.data, error_buf.len);
        mde_buffer_free(&error_buf);
    } else if (status != MDE_OK) {
        *error = mde::status_message(status);
    }
    if (status == MDE_ERR_JS_EXCEPTION) {
        /* Runtime-agnostic envelope: the QuickJS port reports the bare {name,message,stack} capture, which
         * fails the call as code 10 / "JS exception" / detail; an error that already carries its own code
         * (test-vm, other ports) is used verbatim. */
        Value detail;
        std::string parse_error;
        if (mini_json::parse(*error, detail, parse_error) && detail.is_object()) {
            const Value* code = detail.find("code");
            if (code == nullptr || !code->is_int()) {
                *error = mini_json::dump(mde::make_error(MDE_ERR_JS_EXCEPTION, "JS exception", detail));
            }
        }
    }
    return status;
}

std::string mde_engine::staged_key(const std::string& load_key) const {
    return std::to_string(actor_applied_epoch) + ":" + std::to_string(generation) + ":" + load_key;
}

// One module: verified staged bytes (a completed off-actor load) -> inline script -> off-actor load.
// A module whose script cannot be obtained is never evaluated and never recorded as loaded.
mde_status_t mde_engine::stage_module(const mde::CatalogEntry& entry, const std::string& load_key,
                                      const std::string& module_key, std::string* error, std::string* pending,
                                      std::string* reason) {
    const bool verify = verify_artifact_md5 || entry.explicit_delivery_mode;
    const auto staged_it = staged.find(staged_key(load_key));
    if (staged_it != staged.end()) {
        const std::string script = staged_it->second.second;
        staged.erase(staged_it);   // consumed exactly once: a failed eval never retries from cached bytes
        return eval_module(module_key, script, error);
    }
    if (!entry.script.empty()) {
        if (verify && !entry.md5.empty() && mde::md5_hex(entry.script) != entry.md5) {
            *error = "artifact_md5_mismatch";
            *reason = "artifact_md5_mismatch";
            return MDE_ERR_MALFORMED_JSON;
        }
        return eval_module(module_key, entry.script, error);
    }
    *pending = load_key;   // needs disk / remote bytes: the caller parks its call and submits a load
    return MDE_ERR_NOT_READY;
}

mde_status_t mde_engine::ensure_modules(const mde::CatalogSnapshot& snap, const std::string& ability, std::string* error,
                                        std::string* pending, std::string* reason) {
    pending->clear();
    reason->clear();
    if (!base_loaded) {
        mde_status_t status = stage_module(snap.base, "base", "base:" + snap.base.entry_key, error, pending, reason);
        if (status != MDE_OK) {
            if (!pending->empty()) {
                return status;   // parked: nothing ran yet
            }
            /* a half-executed base leaves a dirty context: drop everything before the next attempt */
            if (js.reset_context != nullptr) {
                try {
                    js.reset_context(js.ctx);
                } catch (...) {
                }
            }
            return status;
        }
        base_loaded = true;
        base_md5 = snap.base.md5;
        base_semver = snap.base.semver;
        publish_loaded();
    }
    if (loaded.find(ability) == loaded.end()) {
        const mde::CatalogEntry* entry = snap.find_ability(ability);
        if (entry == nullptr) {
            *error = "ability not in catalog";
            return MDE_ERR_NOT_FOUND;
        }
        const mde_status_t status = stage_module(*entry, ability, "ability:" + ability, error, pending, reason);
        if (status != MDE_OK) {
            return status;
        }
        loaded[ability] = mde::LoadedModule{entry->md5, entry->semver, generation};
        publish_loaded();
    }
    return MDE_OK;
}

void mde_engine::reload_context() {
    ++generation;
    pending_loads.clear();   // every waiter is settled below; late completions for the old generation are dropped
    staged.clear();
    const auto pending = calls;
    for (const auto& entry : pending) {
        settle(entry.second, MDE_EVENT_ERROR, dump_error(MDE_ERR_CANCELLED, "context reloaded"), MDE_ERR_CANCELLED);
    }
    const auto leftover = reverse_tickets;
    for (const auto& entry : leftover) {
        release_reverse_ticket(entry.first, false);
    }
    if (js.reset_context != nullptr) {
        try {
            js.reset_context(js.ctx);
        } catch (...) {
        }
    }
    base_loaded = false;
    base_md5.clear();
    base_semver.clear();
    loaded.clear();
    publish_loaded();
}

void mde_engine::apply_snapshot(std::shared_ptr<const mde::CatalogSnapshot> snap, bool record_fallback) {
    if (snap == nullptr) {
        return;
    }
    if (base_loaded && (!snap->has_base || snap->base.md5 != base_md5 || snap->base.semver != base_semver)) {
        reload_context(); /* base changed: every in-flight call is cancelled, the runtime starts over */
    }
    std::vector<std::string> dropped;
    for (const auto& entry : loaded) {
        const mde::CatalogEntry* current = snap->find_ability(entry.first);
        if (current == nullptr || current->md5 != entry.second.md5 || current->semver != entry.second.semver) {
            dropped.push_back(entry.first);
        }
    }
    for (const std::string& name : dropped) {
        if (js.evict_module != nullptr) {
            try {
                js.evict_module(js.ctx, name.c_str());
            } catch (...) {
            }
        }
        loaded.erase(name);
    }
    if (!dropped.empty()) {
        publish_loaded();
    }
    emit_obs_event(MDE_OBS_INFO, "catalog.apply",
                   mde::obs_fields({{"has_base", Value(snap->has_base)},
                               {"abilities", Value(static_cast<int64_t>(snap->abilities.size()))}}));
    staged.clear();   // catalog moved on: bytes fetched for the previous snapshot are never evaluated
    cell.store(std::move(snap));
    if (record_fallback) {   // a background commit leaves the foreground (code, reason) pair alone
        clear_fallback();
    }
}

