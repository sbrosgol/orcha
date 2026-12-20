---
name: new-plugin
description: Write or change an Orcha command plugin (commands/<Name>/ - ICommand implementation, manifest.json, CMake, cooperative cancellation, failure contract, rollback, tests, signing for upload). Use when asked to add a new command/step type, wrap a tool or API as a plugin, or change a bundled plugin's behaviour or parameters.
---

# Command plugins

A plugin is a shared library that exports `create_command()` and the ABI
version, plus a `manifest.json` beside it. Bundled plugins live in
`commands/<Name>/`; the top-level `CMakeLists.txt` globs that directory, so a
new folder with a `CMakeLists.txt` is picked up after re-configuring
(`cmake cmake-build-debug`) and builds into `cmake-build-debug/commands/<Name>/`
with its manifest copied next to it. Copy `commands/ShellExec` (cancellable,
uses `Process.hpp`) or `commands/HttpRequest` (uses `HttpClient.hpp`) rather
than `EchoCommand` (too simple to show the contracts).

## The contract (CLAUDE.md "Contracts")

- **Implement `execute_with_control(params, control)`** and make `execute(params)`
  call it with `{}`. Anything that blocks polls `control.should_stop()` or
  bounds waits with `control.remaining()`. Use `Orcha::Process::run_shell` /
  `commands/HttpClient.hpp`; never `popen`, `system`, `sleep` loops or
  synchronous Beast calls (their timeouts don't apply).
- **Failure**: throw, or return `{"success": false, "error": "<message>"}`.
  Add `"retryable": false` when repeating the call cannot help (bad input,
  permission denied, not found): a step with `retry` then stops at once.
  Steps with `retry` may run your command several times, so say in the
  manifest/README whether it is safe to repeat.
  Never return a success-looking object for a failure. Distinguish timeout
  from cancellation in the message (see ShellExec).
- **Validate parameters** up front: required ones present, types checked with
  `is_string()`/`is_number_integer()` before `get<>()` (a wrong type is an
  error message, not a crash or a silent default). Override `validate()` when
  the check is cheap and static.
- **Output** is JSON that later steps reference as `{{stepN.output.x}}`: keep
  keys stable and documented, bound its size (truncate large stdout/bodies and
  say so), and don't echo secrets (tokens, passwords, connection strings) into
  output or logs.
- **Rollback**: set `metadata().supports_rollback = true` only if
  rollback really undoes the step; it must be idempotent and safe to call
  after a partial `execute`. Override
  `rollback_with_control(params, output, control)` to get what the step
  returned (e.g. the id of what it created; null if the output was dropped)
  and the rollback's own `idempotency_key()` (different from the step's, so
  a provider does not replay the forward call), plus `control.host()` as in
  `execute`; the default calls
  `rollback(params)`.
- **Retries and idempotency**: `control.attempt()` is 1, then 2.. when a step
  with `retry` runs again; `control.idempotency_key()` is the same for every
  attempt of that step of that run (opaque, at most 64 chars: never parse
  it). A command with side effects elsewhere should pass it on (e.g. an
  `Idempotency-Key` header) so a retried call takes effect once, and declare
  `metadata().idempotency` (`Idempotent`, or `Keyed` if it passes the key
  on; default `Unknown`).
- **Host services**: `control.host()` (may be null) offers
  `report_progress`, `heartbeat`, and per-plugin `config`/`secret` (check
  `host()->version()` before newer methods). Use secrets from there, never
  from params (params land in run history). New optional interfaces go
  through `query_extension`, new metadata through `metadata().extensions`:
  no ABI bump.
- **Stopping**: the engine reports a failure as a cancel only if the command
  saw the stop (`stop_requested()`/`should_stop()` returned true on it or a
  copy, it took `stop_token()`, or called `note_stop_observed()`). A helper
  given `unobserved_stop_token()` leaves that to you: call
  `stop_requested()` when deciding why it failed. Return your real error when
  the failure was your own. Helpers must finish before you return.
  `control.max_output_bytes()` is the step's output limit: more fails the
  step, so don't buffer beyond it (`Process`/`HttpClient` apply it); if you
  stop because of it, return `{"success": false, "error": …,
  "output_limit_exceeded": true}` (a `Limit` failure: not retried, not a
  breaker failure).
- **ABI** (3): expand `ORCHA_PLUGIN_ABI_EXPORT()` exactly once (it also exports
  the build fingerprint: build with the server's compiler, standard library
  and nlohmann/json, or the registry refuses the plugin); `extern "C"
  create_command()` returns `new` of a `final` class. No globals with
  non-trivial destructors that outlive a call, no background threads that
  outlive `execute` (the library is unloaded when the last command reference
  goes away), no exceptions across the C boundary.
- **Metadata = manifest**: `name`, `version`, `description`, `tags` and every
  parameter (`name,type,required,description,default,example`) must agree
  between `metadata()` and `manifest.json`; the admin UI and `/commands` show
  them. The command `name()` is what workflows use (`snake_case`) and must
  equal the manifest `name` (or, without a manifest, the library file name
  minus `lib` and the extension): the loader refuses a mismatch, because key
  scopes and bundled-override checks are made on that name.
- **Versions** follow SemVer (`1.2.0`, `1.2.0-rc.1`): the downgrade check
  orders pre-releases below their release.
- **No fixed shared paths.** Downloads/extractions go to a per-run temp dir
  (two runs of the same step may run at once), are checksum-verified before
  use, and are cleaned up; never `remove_all` a directory relative to the
  server's working directory. Bound captured output (`HttpClient` body limit,
  truncated stdout).

## Security

Plugins run with the server's privileges. Treat every parameter as untrusted
(it may come from a step output placeholder). Never build a shell string from
parameters unless the plugin's purpose is to run shell (and then say so in the
description); prefer argv-style execution. Restrict schemes/hosts for network
plugins when that is the plugin's job, and never disable TLS verification by
default.

## Plugins that call an LLM (`ai`, `agent`)

See the AI activities track in the `wf-roadmap` skill. AI plugins are
**provider-neutral**: Claude, OpenAI, Ollama and the major clouds (Bedrock,
Vertex, Azure/Foundry) sit behind one adapter interface and one normalized
result (`text`, `json`, `stop`, `usage`, `provider`, `model`). Steps name a
server-side provider profile; base URLs and keys come only from server config
or the environment, never from params, and never appear in step output, logs
or errors. Write each adapter from its provider's current docs (for Claude,
load the `claude-api` skill), never from memory: model IDs and request fields
change often. Use raw HTTP through `HttpClient.hpp` (streamed, bounded by
`control.remaining()`, cancellable). A refusal or max-tokens stop returns
`success:false` with a clear message. Validate `output_schema` in Orcha
whatever the provider, and return the validated JSON object as the output, so
placeholders can reach its fields. A profile that lacks a feature the step
needs fails at start; never fall back silently. An
`agent` plugin never runs tools itself: tool calls go back to the engine as
allowlisted Orcha commands. Test each protocol adapter against a local fake endpoint (as
`TimeoutTests` does with a Beast server), never the real API in the suites.

## Tests

- Unit-test the command class directly where it has logic (parameter
  validation, output shape, failure → `success:false`), in a `tests/*.hpp`
  suite registered in `run_new_features_tests()` with `ORCHA_ASSERT*`.
- Test cancellation: run it with an `ExecutionControl` whose deadline is short
  and assert it returns promptly with the timeout message (pattern:
  `tests/TimeoutTests.hpp`).
- Engine-level behaviour (failure stops the workflow, rollback called) uses a
  test plugin built in the root `CMakeLists.txt` like `orcha_test_slow_plugin`.
- End to end: start the server (`server-smoke` skill) and POST a workflow using
  the new command with `Prefer: wait=10`; check `/commands` lists it.

## Shipping it as an upload instead of bundled

Uploaded plugins are packaged and signed with `scripts/orcha-plugin-sign.sh`
(see README "Uploading Plugins"); the signature covers the library file name,
so sign the exact files you upload. Name scopes and `override_bundled` on the
server's key decide whether it may install. Test with the `server-smoke`
upload scenario.

## Checklist before done

Build (`cmake --build cmake-build-debug -j 8`), both test executables pass,
manifest/metadata agree, the README command list (if any) and a sample in
`sample_workflows/` cover it, `cpp-reviewer` on the diff; `concurrency-reviewer`
if it spawns threads or processes.
