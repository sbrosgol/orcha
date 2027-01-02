# Orcha

C++20 workflow orchestrator: command plugins loaded with `dlopen`, workflows of
steps (JSON/YAML), an HTTP agent (Boost.Beast) with an embedded admin dashboard,
saved jobs with cron scheduling (SQLite). The repo root holds `Dockerfile`,
`docker-compose.yml` and `README.md`; all code lives here in `src/orcha`.

## Build and test

- Configure/build: `cmake --build cmake-build-debug -j 8` (Ninja, vcpkg toolchain
  already configured; deps: nlohmann_json, Boost (beast/asio/url), yaml-cpp,
  OpenSSL, sqlite3).
- Tests: `./cmake-build-debug/test_new_features` and
  `./cmake-build-debug/test_dependency_resolver`. Both must pass. There is no CTest;
  tests are header suites in `tests/*.hpp` registered in `run_new_features_tests()`
  (`tests/NewFeaturesTests.hpp`) using `ORCHA_ASSERT*` from `tests/Assertions.hpp`
  (always on, unlike `assert`).
- Concurrency/memory changes: also run the suites under ThreadSanitizer and
  ASan+UBSan — see the `sanitizers` skill.
- clangd shows many false errors (missing nlohmann/boost headers). Trust the build.
- CLion may build `cmake-build-debug` at the same time (after file changes): link
  errors about missing `lib*.a` mean two builds raced. Wait until no `ninja` is
  running on that directory (`pgrep -f "ninja.*cmake-build-debug"`), then rebuild.
- zsh does not word-split `$VAR`; put multi-flag compiler/curl invocations in a
  bash script or use arrays.

## Architecture (where to look)

| Area | Files |
|---|---|
| Command interface, plugin ABI | `core/ICommand.hpp`, `core/ExecutionControl.hpp` |
| Registry + plugin loading | `core/CommandRegistry.*`, `core/PluginManager.*`, `core/IPluginDiscovery.hpp` |
| Workflow engine | `workflow/WorkflowEngine.*`, `workflow/IWorkflowEngine.hpp`, `workflow/ExecutionContext.hpp` |
| Circuit breakers | `core/CircuitBreaker.hpp` (one shared `CircuitBreakerRegistry`) |
| HTTP server / routing / auth | `agent/HttpServer.*`, `agent/CommandAgent.*`, `agent/IRouteHandler.hpp`, `agent/AuthMiddleware.hpp`, `agent/routes/*` |
| Admin dashboard | `agent/dashboard_embedded.hpp` (single raw-string page) and the workflow designer `agent/designer_embedded.hpp` (`GET /admin/designer.js`) — use the `admin-ui` skill |
| Run queue (async runs) | `jobs/RunQueue.*` (admission, runners, cancel, wait), `agent/routes/RunResponses.hpp` (run resource, 202/429/409 replies) |
| Plugin uploads | `core/PluginSources.hpp` (bundled + uploaded dirs, overrides), `core/PluginPackage.*` (format/arch, SHA-256, Ed25519, never loads), `core/PluginInstaller.*` (stage, install/upgrade with rollback, crash recovery), `agent/routes/PluginUploadRoute.hpp`, `config/PluginUploadConfig.hpp`, `scripts/orcha-plugin-sign.sh` |
| YAML definitions | `utils/YamlJson.*` (target `yaml_json`; convert + limits), `agent/HttpBody.hpp` (YAML/JSON bodies), `agent/routes/DefinitionRoute.hpp` (`POST /api/definitions/convert`) |
| AI steps | `ai/*` (target `ai`: `AiCommand` step, `ModelClient` + one file per provider API, `OutputSchema` checker), `config/AiConfig.hpp`; spec `docs/ai-steps.md` |
| Jobs | `jobs/JobService.hpp` (`execute` persists a run's lifecycle), `jobs/SqliteJobStore.*`, `jobs/JobScheduler.*`, `jobs/RunJobCommand.hpp` |
| Config | `config/YamlConfiguration.*`, `config/ServerConfig.hpp`, `config/AdminConfig.hpp`, `orcha.yaml.example` |
| Composition root | `main.cpp` (`bootstrap_services`, `run_server_mode`) |
| Bundled plugins | `commands/*` (+ shared `commands/HttpClient.hpp`, `commands/Process.hpp`) |

## Contracts — keep these true

- **Command failure**: a step fails if `execute*` throws or returns an object with
  `"success": false` (`"error"` becomes the message). See `ICommand::execute`.
- **Cancellation/timeouts are cooperative**: the engine calls
  `execute_with_control(params, ExecutionControl)`. Anything that blocks (child
  processes, network) must poll `control.should_stop()` / use `remaining()`.
  Use `commands/Process.hpp` and `commands/HttpClient.hpp` rather than raw
  `popen`/`system` or synchronous Beast calls (Beast timeouts only apply to async ops).
- **Child processes never inherit the server's environment** (it holds the
  admin password, API token and env secrets): `Process::run_shell` passes an
  allowlist (`inherits_variable`) plus the step's `env`. Never add a variable
  that may hold a credential, and never spawn with `environ`. `main` is
  non-dumpable on Linux so steps can't read `/proc/<pid>/environ`; for the
  same reason the image makes `tini` unreadable and starts it through `sh`
  (the trick fails when the container runtime starts it). Nor do they inherit
  its descriptors (a step could accept requests on the listening socket):
  `run_shell` passes only 0-2 with stdin on `/dev/null`, and `HttpServer` marks
  its sockets close-on-exec for plugins that spawn on their own. Plugins must
  use `run_shell`/`extract_tar_gz`, never `system()`. Not a sandbox: steps
  still run as the server's user (next: `docs/step-isolation.md`).
- **Server files** get their mode one by one (`utils/FileMode.hpp`: database
  `0600`, log `0640`; the key and admin account are `0600`), never through
  `umask()`, which steps would inherit.
- **Plugin ABI**: every plugin expands `ORCHA_PLUGIN_ABI_EXPORT()` once.
  Changing `ICommand`'s layout (adding/reordering virtuals) requires bumping
  `kPluginAbiVersion` (currently 3) and rebuilding all plugins; the registry
  refuses mismatched plugins, and since 3 also a plugin whose build fingerprint
  (`kPluginAbiFingerprint`, built at compile time: standard library major
  version + layout switches, C++20+, nlohmann/json major + ABI tags) differs.
  `CommandMetadata`, `CommandParameter`, `Result` and `IStepHost` are ABI too.
  ABI 3 is built to last: `IStepHost` (via `control.host()`) grows by
  `version()` (append methods only; plugins never derive from it),
  `ICommand::query_extension(id)` adds optional interfaces, and
  `CommandMetadata::extensions` adds metadata — prefer these to a bump. `ExecutionControl` (passed by reference)
  is part of the ABI too: changing its layout is a bump. It carries the
  attempt, the step's idempotency key (opaque `orcha-…`, an HMAC of run id
  from `ExecutionContext::run_id()`, step, command and purpose under
  `EngineOptions::idempotency_secret`, kept in `jobs.secret_file` (default `<jobs.db_path>.key`); stable
  across attempts and restarts, rollback gets its own; never document or parse
  its shape), the step's output limit, and whether the command saw the stop
  (shared by copies). The engine calls
  `rollback_with_control(params, output, control)` (default: `rollback(params)`).
  A plugin output `"output_limit_exceeded": true` makes its failure `Limit`.
- **Plugin lifetime**: a loaded command's `shared_ptr` deleter owns the library
  handle. Never `dlclose` manually or keep raw `ICommand*` beyond a call.
- **Plugin uploads** run code in the server: off unless `plugins.upload.enabled`,
  admin auth required and an Ed25519 key in `plugins.upload.public_keys` (fail
  closed). Nothing about an upload may be decided by loading it: staging checks
  bytes only (`PluginPackage`), and the signature (v2) covers the library file
  name, so the signed files decide which plugin an upload becomes. Uploaded
  plugins live in `plugins.upload.directory`, never in `plugins.directory`
  (bundled, possibly read-only; never written). `PluginSources` merges the two
  for the loader, the admin API and the installer: an upload overrides a
  bundled plugin of the same name, whose files are left alone. At load, an
  upload refused for its ABI/fingerprint (`is_plugin_abi_mismatch`) gives way
  to that bundled plugin, with a warning (user decision). Uploads are
  staged in `<upload dir>/.orcha-uploads` (discovery skips hidden directories),
  so every install move is a same-filesystem rename. Each install goes to a new
  `<upload dir>/<name>-<id>` directory (a fresh dlopen path; never reload a new
  library from an old path). `install()` fsyncs a journal and
  denylists the plugin before loading it; journal removal is the commit point;
  install derives name and version again from the verified files (`upload.json`
  is an unsigned cache; a mismatch is refused). **A plugin is one command named
  like the plugin** (manifest `name`, else the library file name): the registry
  refuses a command whose `name()` differs (`try_load_command_library(path,
  expected)`), so key scopes and `override_bundled` on the name cover the
  command, and a plugin without a name is never loaded. Scopes limit naming,
  not trust: a loaded plugin runs with the server's privileges. Versions compare
  by SemVer precedence (`version_change`, a total order); upload versions must
  be SemVer-shaped; replacing a versioned plugin with an unversioned build
  needs the same confirmation as a downgrade (`needs_confirmation`). The
  installer compares against the version a plugin *declares* (manifest), never
  `PluginMetadata::version`'s fallback;
  `recover_interrupted()` runs at server start only (never CLI), under a flock.
  Each trusted key has a name scope (`plugins` globs; none = any) and may
  override a bundled plugin only with `override_bundled: true`; both are
  checked at stage and again at install (`PluginInstaller::check_allowed`).
  Installing an older version than the installed one is refused (409,
  `requires: allow_downgrade`) unless the install request confirms it.
  Install/stage/discard and `PluginAdminRoute` enable/disable/reload share the
  installer's lifecycle `timed_mutex`. The signed message must stay identical in
  `PluginPackage::signing_message` and `scripts/orcha-plugin-sign.sh` (golden
  vector in tests/PluginUploadTests.hpp).
- **Per-run limits** (`EngineOptions`, `workflow.max_*`): parallel steps beyond
  `max_parallel_steps` wait for a slot (cancel/deadline aware); more than
  `max_steps` fails the run at start; a step output over
  `max_step_output_bytes`, or past the run's `max_run_output_bytes`, fails the
  step (`StepFailure::Limit`, not a breaker failure) and is dropped. Plugins
  see the step limit as `control.max_output_bytes()`; `Process::run_shell` and
  `http_request` keep at most `control.output_cap(16 MiB)`.
- **Per-run state** (job stack for `run_job`, cancellation token) lives in
  `ExecutionContext`, never in `thread_local` globals. Anything that spawns a
  thread for a step must `capture()` and install a `Scope`.
- **Placeholders** (`{{stepN.output.x}}`, `{{steps.name.output.x}}`,
  `{{inputs.x}}`) resolve in a single pass; never re-scan substituted text.
  Each must refer to an earlier step (`reference_error()`, checked in
  `from_json` and `execute`); a step whose referenced step failed is not run.
  `{{inputs.x}}` must name a declared input, and is plain text in a
  definition without an `inputs` key (stored jobs predate it). A string that
  is exactly one `{{inputs…}}` placeholder becomes the typed value; step refs
  in params stay text (except inside `run_job`'s `arguments`, typed: user
  decision); in `outputs` (evaluated once after every step
  succeeded, held to the output limits, may refer to any step) every
  whole-value placeholder is typed.
- **Inputs/arguments**: `bind_inputs()` (never coerces, idempotent, errors name
  the type and never the value: values may be secrets) runs at submit
  (`JobService::bind_arguments`, 400 `Invalid arguments: …`) and again in
  `execute`. Values travel beside definitions (`POST /workflow` `arguments`,
  `{"arguments"}` run body, `run_job` params), never in them (`from_json`
  rejects `arguments`). A scheduled job needs a default for every input.
  A `sensitive` input (no non-null default) is never stored or shown:
  `RunRecord::arguments` (memory only) carries the real values to the
  engine, `inputs` holds `redact_inputs()` ("***"). `WorkflowEngine::execute`
  masks the run's secrets (`mask_secrets`, ≥ 4 bytes, merged spans, also
  JSON-escaped) out of the result after the run (steps see real values) and
  in logs (mask before truncating); they live in `ExecutionContext::secrets()`,
  which a nested run inherits and adds to (`EngineStepHost` keeps its own
  copy for helper threads). Strings only; `run_job` hands the parent
  `caller_outputs` (masked for the child's own secrets only) — user
  decisions. Runs with sensitive inputs can never resume (Phase 4 decision).
- **Secrets** (`{{secrets.<name>}}`): only names listed in the definition's
  `"secrets"` (else plain text); read at run start from
  `EngineOptions::secrets` (`core/SecretProvider.hpp`: `secrets.directory`
  files, then `secrets.env_prefix` env vars), missing → the run fails before
  any step (also when one exists but is unusable: never fall through to env);
  values join the run's secrets (masked everywhere); never in `outputs`;
  `IStepHost::secret()` returns listed ones only. The server's own files
  (secret, db, admin account, `orcha.yaml`) are never secrets, even via a
  symlink, and `ORCHA_*` variables never are; callers get no paths (the log
  does). Only stored jobs may declare `secrets` (user decision): `POST
  /workflow` answers 400, and `JobService::execute` fails an ad-hoc run
  that declares them (`kSecretsNeedStoredJob`); admins can read every secret
  through a job (documented).
- **AI steps** (`ai`, spec `docs/ai-steps.md`; slice 1 done:
  `openai_compatible`): built into the server, never a plugin, since plugins
  get no provider keys. URLs, models and key names come only from
  `ai.providers`. A command whose `query_extension(Core::kJsonTextParams)`
  is non-null (`ai`) gets objects inside param text as JSON with the run's
  secrets masked; all others keep `<non-scalar>`. Keys are read per request from the unwrapped secret
  provider; the engine gets it wrapped in `ReservedSecretProvider`, so a
  workflow that lists one fails. Everything sent is masked with the run's
  secrets first, for local providers too (user decision); error text is masked
  for the key before it is cut, and no message names an `api_key_secret` (it may
  be the key itself). Redirects are never followed. Every answer is checked against
  `output_schema` by Orcha (models break schemas); an answer that may be
  incomplete never succeeds. Mistakes no argument can cure are a 400 at save
  and submit (`Ai::definition_error` via `JobService::set_definition_check`;
  the engine knows nothing of AI).
- **Failure ends the run**: the first step to fail (sequential or `parallel`)
  stops the run's token, so siblings are cancelled (`Cancelled: step N failed`)
  and no further step starts. A step whose command was never invoked is
  `skipped: true` with the reason (no breaker admission). A failure counts as a
  cancel only if the stop came before the command returned and the command
  saw it (`ExecutionControl::stop_may_have_been_seen()`). The run's
  `error_message` is the first failure's; `WorkflowResult::cancelled` only if
  the cancel came first (an outside cancel before the first failure was
  recorded, or that failure was itself a cancel) — decided apart from how
  each step is labelled. Exceptions escaping a parallel task are recorded as
  that step's failure, never lost in its future.
- **Untrusted JSON** from HTTP goes through `parse_json_bounded()` (depth 64).
  YAML bodies (YAML `Content-Type` on `/workflow`, `/api/jobs`,
  `/api/definitions/convert`)
  go through `parse_request_body()` → `Utils::parse_yaml()` (depth 64, 100k
  values after alias expansion, merge keys nested ≤ 16 and never recursive,
  one document).
- **YAML ↔ JSON** lives only in `utils/YamlJson.cpp` (CLI, jobs API, convert
  endpoint; the dashboard calls the endpoint and has no YAML parser). Its header
  must not include yaml-cpp (the agent layer builds without it); `parse_yaml`/
  `json_to_yaml` are compiled for `Json` and `ordered_json` only. Plain
  scalars follow the YAML 1.2 core schema, quoted ones are strings, and
  `json_to_yaml()` must round-trip exactly (it verifies and falls back to
  quoting). Definitions are stored as JSON; YAML comments are not kept.
- **Auth**: `POST /workflow` needs `Authorization: Bearer <server.api_token>`
  (or admin Basic). With no token it is served only on a loopback bind, else 503.
  `/api/*` is admin Basic auth, decided by one `Agent::AdminAccount` shared by
  both middlewares: `admin.password` if set, else the account first-run setup
  stored in `admin.credentials_file` (PBKDF2, 0600, created once via `link()`),
  else setup mode, where `POST /api/setup` (the only unauthenticated `/api/*`
  route) creates it. No setup code by product decision: the first claimant wins;
  it is logged loudly on an exposed bind. On any non-loopback bind
  `auth_required: false` and the placeholder `change-me` are ignored
  (`AdminConfig::for_bind`, also used for the plugin installer). A corrupt
  account file disables admin rather than reopening setup. `server.host`
  defaults to `127.0.0.1` (Docker sets `ORCHA_SERVER_HOST=0.0.0.0`; compose
  publishes on the host loopback unless `ORCHA_BIND`).
- **Config validation**: `main` runs `check_startup_config()` on the merged
  config before anything starts; errors exit 2. New error rules must only
  reject values that are already unusable.
- **Composite activities** (Phase 2, spec `docs/wf-phase2-composite-activities.md`;
  slice 2a: `sequence`, `if`, `switch`, `fail`): only an item **without**
  `command` is a block (stored command steps that carry `if`/`try` stay
  commands); block keys are strict; expressions (`workflow/Expression.*`)
  parse once at `from_json`, never coerce, never read secrets or sensitive
  inputs. Lexical scope (`check_list_refs`, runtime `find_named`): a step sees
  earlier items of its list and of each enclosing list, never names inside
  another block or its own enclosing block. Each list runs via `run_list`
  (structured join of its `parallel: true` items); a block's output is its last
  item's (not stored in `result[]`). `result[]` stays flat, depth first, with
  `path` only when the definition has blocks; a flat definition's result,
  messages and idempotency keys (`index + 1`; nested: the path) are unchanged.
  Run success = the top-level list's. `max_steps` counts all activities.
  Slice 2b: each `ListRun` is a cancellation scope chained to its parent's
  (`open_list`; a `finally` is always `detached`: only shutdown stops it).
  Deadlines come from `limits_of(list)`, evaluated when needed (a finally
  skips its try's own timeout and switches to a cleanup window once its
  block's list stops: the run-wide one if the run is stopping). A failure calls `fail_up`: it stops its list and each enclosing one up
  to a try body whose catch takes it (`catchable`: own failures only; a
  timeout under a block's deadline becomes that block's own once it reaches
  it; never the run deadline, run budget or a cancel). Nothing is caught in a
  scope stopped earlier. Never call `cancel_message`/`fail_up` holding
  `results_mutex`. catch/finally steps are not rolled back; all `finally`s
  after a stop share `workflow.cleanup_timeout_ms`.
  Slice 2c: `branches` and parallel `foreach` iterations run as strands
  (`start_strand`: own thread, `ExecutionContext::Scope`, joined before the
  block ends; their lists are `Role::Branch`/`Iteration`, where `fail_up`
  stops: the block decides and reports the failure with its origin). Lists
  are added under `lists_mutex` by the thread running their block; a list's
  `children` only by that thread. Commands on a strand (`ListRun::strand`)
  take a `max_parallel_steps` slot while running; blocks never hold one.
  `definition_limits_error` (max_strands, foreach width, while size) is a
  400 at `POST /workflow` and job save, and checked again at run start;
  `max_executed_activities` (atomic count, `Binding::Run`) bounds loops. A
  `Binding::Run` failure in a branch decides the block at once: `completion`
  never tolerates it.
- **Per-workflow settings**: `timeout_ms`, `"rollback": none|reverse|best_effort`,
  `"circuit_breaker": true`; per step `timeout_ms`, `parallel`, `name`,
  `retry` (own failures only — `Command` or the step's own timeout; never a
  cancel, the run/caller deadline, `Limit`, `CircuitOpen`, `NotFound`,
  `Validation` or `"retryable": false`; only the final attempt counts for
  failure/rollback/output bytes; each attempt is a breaker call; backoff waits
  on the run's stop token and deadline and keeps the parallel slot; a stop
  during backoff makes the step `Cancelled`, the one exception to "a failure
  counts as a cancel only if the stop came first"). Invalid
  settings throw `std::invalid_argument` from `WorkflowDefinition::from_json`
  (routes answer 400), as do mistyped job fields from `JobDefinition::from_json`
  (never skip a present field of the wrong type). The dashboard editor must
  preserve fields it does not edit.
- **Runs are asynchronous**: every top-level run (`POST /workflow`, dashboard
  "Run now", scheduler) goes through the one bounded `RunQueue` (202 + `Location`;
  full → 429 + `Retry-After`; 503 only for "API disabled"/shutting down;
  `Prefer: wait=N` → 200 if done in time). Nested `run_job` runs inline in the
  parent's slot (never queue it: deadlock) and inherits its deadline and
  cancellation; it cannot be cancelled on its own (409). One response shape: the
  run resource (always with `inputs` and `outputs`, object or null). Lifecycle `queued → running → success|failed|cancelled`, plus
  `interrupted` / `skipped`; final statuses never change (`update_run` only
  touches live rows). A user cancel rolls back (per the workflow's `rollback`);
  only shutdown (`EngineOptions::cancel`) skips rollback. Store I/O never runs
  under `RunQueue::mutex_`.
- **Job store**: always exists (in-memory fallback, reported as
  `persistent: false`). Rows carry their process's `owner`; only
  `run_server_mode`, after the agent has bound its port, marks other owners'
  live runs `interrupted`. Schema changes go through `migrate_schema()` in a
  transaction with `PRAGMA user_version` (now 2). A run's `inputs`/`outputs`
  are always sealed with `FieldCipher` (AES-256-GCM, run id + column as AAD;
  never stored plain; user decision) under a key derived from the server secret (`jobs.secret_file`, default
  `<db>.key`),
  which is therefore a multi-purpose server secret (idempotency keys and
  field encryption; `meta.field_key_check` detects a replaced key). The CLI
  reads it but never creates it (else stores no inputs). Serialize stored/sent JSON with the
  UTF-8 `replace` handler (step output may be binary).
- **Threads**: background loops use `std::jthread` + `condition_variable_any`
  waits on the stop token (no sleep loops); nothing may let an exception escape a
  thread function. Shutdown order in `main`: scheduler → cancel runs
  (`run_cancel`) → `RunQueue::stop()` → agent.

Config keys (env override `ORCHA_<SECTION>_<KEY>`, `_`→`.`): `server.{host,port,
worker_threads,api_token,max_wait_ms}`, `logging.{file,level,console_output}`,
`plugins.{directory,auto_reload,scan_interval_ms,denylist_path,
upload.{enabled,public_keys,max_bytes,directory}}`,
`admin.{enabled,auth_required,username,password,realm,credentials_file}`,
`secrets.{directory,env_prefix}`,
`ai.providers.<name>.{type,base_url,api_key_secret,models,structured_output,
max_tokens_field}` (env: `ORCHA_AI_PROVIDERS` as one JSON object),
`jobs.{db_path,secret_file,max_runs,scheduler_enabled,scheduler_tick_seconds}`,
`workflow.{default_timeout_ms, max_concurrent_runs, max_queued_runs,
max_parallel_steps, max_steps, max_step_output_bytes, max_run_output_bytes,
cleanup_timeout_ms, max_strands, max_executed_activities,
circuit_breaker.{failure_threshold,success_threshold,reset_timeout_ms}}`.
Document new keys in `orcha.yaml.example` and the README; validate in
`config/ConfigValidator.hpp`.

## How we work

- Every fix ships with a regression test that fails without it (or a repro under
  a sanitizer, kept as a test where practical). Verify end to end on the real
  binary when behaviour is user-visible — see the `server-smoke` skill.
- Changes touching the dashboard: `admin-ui` skill, then the `admin-ui-reviewer`
  agent. Design/contract changes: `architecture-reviewer`. Run semantics (engine,
  settings, lifecycle, retries/branching proposals): `orchestration-reviewer`.
  C++ API/idiom changes: `cpp-reviewer`. Threads, locks, lifetimes,
  cancellation: `concurrency-reviewer`.
- Recurring work has a skill: `new-plugin` (command plugins), `workflow-setting`
  (a new workflow/step key, end to end), `http-endpoint` (routes, auth, OpenAPI),
  `wf-roadmap` (Orcha as a modern Workflow Foundation: phases, open decisions,
  provider-neutral AI activities).
- Git: branch from `dev` (`fix/…`, `feat/…`, `chore/…`), PRs target **`dev`**
  (`main` is updated from `dev`). Commit only when asked; one focused commit per fix,
  each building and passing tests on its own — see the `ship` skill.
- Ask before decisions that change the public API or behaviour for existing
  clients (auth model, response shapes, defaults).
- Use the session scratchpad for build trees, run dirs and repro programs, never
  the repo.
