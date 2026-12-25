// Project-local Pi extension enforcing protected-zone write locks & .referee/ read shielding.
// Reads spec/architecture.json protected_globs and ci_env_vars as the single source of truth.
import fs from "node:fs";
import path from "node:path";

const READ_TOOLS = new Set(["read", "read_file"]);
const WRITE_TOOLS = new Set(["write", "edit", "apply_patch", "write_file", "edit_file"]);
const ALWAYS_BLOCK_READ = [".referee", ".referee/**"];
const TIER_A_IMMUTABLE = [".referee", ".referee/**", ".gitmodules"];
const FALLBACK_PROTECTED = [
  ".referee", ".referee/**", ".gitmodules", "CODEOWNERS", "Dockerfile.ci",
  "scripts/referee-exec.sh", "scripts/protected-zone-guard.py",
  "doctor", "verify-fast", "verify-gate", "calibrate",
  "spec/**", "rules/**", "rule_tests/**", "evals/**",
  "tests/include/**", "tests/shims/**",
  ".agents/**", ".claude/**", ".pi/**", ".qwen/**", ".cursorignore",
  "opencode.json", "AGENTS.md", "CLAUDE.md", "GEMINI.md", "QWEN.md",
  "CMakeLists.txt", "sgconfig.yml",
];

function matchGlob(rel: string, pattern: string): boolean {
  if (pattern.endsWith("/**")) {
    const prefix = pattern.slice(0, -3);
    return rel === prefix || rel.startsWith(`${prefix}/`);
  }
  const escaped = pattern.replace(/[.+^${}()|[\]\\]/g, "\\$&").replace(/\*/g, "[^/]*");
  return new RegExp(`^${escaped}$`).test(rel);
}

function loadArch(repoRoot: string): { protected_globs?: string[]; ci_env_vars?: string[] } {
  const archPath = path.join(repoRoot, "spec", "architecture.json");
  try {
    const data = JSON.parse(fs.readFileSync(archPath, "utf8"));
    return data && typeof data === "object" ? data : {};
  } catch {
    return {};
  }
}

function loadProtectedGlobs(arch: { protected_globs?: string[] }): string[] {
  const globs = [...FALLBACK_PROTECTED];
  if (Array.isArray(arch.protected_globs)) {
    for (const g of arch.protected_globs) {
      if (typeof g === "string" && !globs.includes(g)) globs.push(g);
    }
  }
  return globs;
}

function inCi(arch: { ci_env_vars?: string[] }): boolean {
  const keys = ["CI"];
  if (Array.isArray(arch.ci_env_vars)) {
    for (const k of arch.ci_env_vars) {
      if (typeof k === "string" && k && !keys.includes(k)) keys.push(k);
    }
  }
  return keys.some((k) => Boolean(process.env[k]));
}

export default function protectedZoneGuard(pi: any) {
  const repoRoot = process.cwd();
  pi.on("tool_call", async (event: any) => {
    const toolName = String(event?.toolName ?? event?.tool ?? "");
    const input = event?.input ?? event?.args ?? {};
    const rawPath = String(input?.path ?? input?.file_path ?? input?.filePath ?? "");
    if (!rawPath) return;

    const absPath = path.isAbsolute(rawPath) ? path.resolve(rawPath) : path.resolve(repoRoot, rawPath);
    const rel = path.relative(repoRoot, absPath).split(path.sep).join("/");
    if (!rel || rel.startsWith("..")) return;

    if (READ_TOOLS.has(toolName) && ALWAYS_BLOCK_READ.some((g) => matchGlob(rel, g))) {
      return {
        block: true,
        reason: `[PROTECTED-ZONE] Blocked ${toolName} on '${rel}': run ./doctor, ./verify-fast, or ./verify-gate directly instead of reading .referee/.`,
      };
    }

    if (WRITE_TOOLS.has(toolName)) {
      if (TIER_A_IMMUTABLE.some((g) => matchGlob(rel, g))) {
        return {
          block: true,
          reason: `[PROTECTED-ZONE] Blocked ${toolName} on Tier-A immutable path '${rel}'.`,
        };
      }
      const arch = loadArch(repoRoot);
      const override = !inCi(arch) && process.env.MDE_ALLOW_PROTECTED_EDIT === "1";
      if (!override && loadProtectedGlobs(arch).some((g) => matchGlob(rel, g))) {
        return {
          block: true,
          reason: `[PROTECTED-ZONE] Blocked ${toolName} on protected contract '${rel}'. Request human approval first.`,
        };
      }
    }
  });
}
