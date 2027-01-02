---
name: wf-roadmap
description: Work an item of the Workflow Foundation parity roadmap (Orcha as a modern WF) - phases 0-5 (run-semantics fixes, ABI v3 + workflow inputs/outputs + retries, composite activities, compensation scopes, durable execution with checkpoints/bookmarks/signals, tracking + designer) and the optional provider-neutral AI activities track (ai/agent steps on Claude, OpenAI, Ollama, Bedrock, Vertex, Azure). Use when asked to start or continue a roadmap phase, to add a WF-style activity (if/switch/foreach/while/try, wait/delay, compensate), an AI or agent step, or to check where the roadmap stands.
---

# WF parity roadmap

Orcha is meant to be a modern Windows Workflow Foundation: WF's model
(activities, composition, compensation, persistence and bookmarks, tracking, a
designer), without its plumbing (XAML, WCF correlation, TransactionScope, C#/VB
expressions), plus what modern orchestrators add (retries with backoff,
idempotency keys, HTTP-first async runs, signed plugins, limits).

## Before you start an item

1. Check where things stand: `git log --oneline dev`, and the memory notes on
   the roadmap and the latest review. Don't redo or re-report finished items.
2. Find the item's phase below and check its prerequisites have landed.
3. Write the semantics spec first (syntax in JSON and YAML, rules, an
   edge-case table covering failure, timeout, cancel, rollback, `parallel`, and
   nested `run_job`). Use `orchestration-reviewer` to review the proposal when
   it's more than a fix.
4. Anything in "Decisions" that isn't settled yet is the user's call: ask, giving
   the recommendation, before building on it.

## Status (updated 2026-12-20)

**Done** (each merged into `dev` and pushed):
- Phase 0, run semantics: `ed63a45`.
- Phase 1, activity contract:
  - step `retry` with `retry_on: [error, timeout]` and in-band
    `"retryable": false` (`3158fbf`);
  - plugin ABI 3 with extension points (`9941737`);
  - workflow `inputs`/`outputs`, `run_job` arguments/outputs, run inputs/outputs
    encrypted at rest, `jobs.secret_file` (`c2e505b`);
  - `sensitive` string inputs (`7c06ee3`);
  - `{{secrets.*}}` from `secrets.directory` / `secrets.env_prefix`
    (`feat/secrets-provider`, merged 2026-12-20).

**Left from Phases 0–1** (small; pick up before or alongside Phase 2):
- Nested `run_job` idempotency keys change on each retry of the parent step
  (review with `orchestration-reviewer` before Phase 2/4).
- Rollback of cancelled or timed-out steps is not done (documented). The
  alternative (compensate them and require idempotent rollback) has not been
  put to the user.
- Under heavy CPU load, genuine failures in parallel steps that happen at the
  same time can still be labelled Cancelled.
- Inputs: the CLI cannot pass arguments (it uses the defaults). An `outputs`
  path that names a missing field gives `null` (should it fail the run?).
  There are no stored arguments for scheduled jobs. Should `run_job`'s own
  in-band errors count against the circuit breaker?
- Plugin loading: a typed load-error kind (today a substring match). Should
  an upload refused at `dlopen` also fall back to the bundled plugin? (Ask the
  user.)
- Docker: set `ENV ORCHA_JOBS_DB_PATH` to the data volume, and document
  `secrets.directory=/run/secrets` and `jobs.secret_file` for compose.
- Secrets: only stored jobs may declare them (user decision 2026-12-20;
  `POST /workflow` 400). Open user decisions:
  - `{{secrets.x}}` without a `secrets` key stays plain text, as inputs do.
    Should it be a 400 instead (the syntax is new)? Also, a reference over
    128 characters doesn't match and stays text.
  - On a missing secret, the run keeps its submit-time `inputs` (not
    re-redacted against provider values). Harmless today.
- Sensitive values: no test yet for the exception path. Run lists still carry
  (redacted) `inputs`; consider loading `GET /api/runs/{id}` on select.

**Next**: Phase 2 (composite activities). The spec is `docs/wf-phase2-composite-activities.md` (decisions settled 2026-12-21); build slice 2a first, with designer slice D1 (`docs/wf-visual-designer.md`).
Optional track AI 1 needs only Phase 0; its provider keys can now come from
`IStepHost::secret()` / `secrets.*`.

## The model: WF concept → Orcha

| WF | Orcha |
|---|---|
| Activity (CodeActivity/NativeActivity) | `ICommand` plugin; ABI in `core/ICommand.hpp` |
| XAML | JSON/YAML definition (`WorkflowDefinition::from_json`) |
| Sequence / Parallel | step list / `parallel: true` (`max_parallel_steps`) |
| InArgument/OutArgument, Variables | placeholders today; workflow `inputs`/`outputs` in Phase 1 |
| If, Switch, ForEach, While, TryCatch | composite blocks (Phase 2) |
| CompensableActivity, Compensate, Confirm | `rollback` today; scoped compensation (Phase 3) |
| CancellationScope | `ExecutionControl` + `timeout_ms`; `finally` (Phase 2) |
| Persistence, bookmarks, Delay, Receive | checkpoints, `wait` + HTTP signals, durable `delay` (Phase 4) |
| InvokeWorkflow | `run_job` (inline, inherits deadline and cancel) |
| WorkflowApplication host | `RunQueue` + HTTP agent + `JobScheduler` |
| Tracking participants | run history today; event stream + `/metrics` (Phase 5) |
| Rehosted designer | dashboard editor (Phase 5 for nested blocks) |

**Durability is by checkpoint, never by replay.** Steps are arbitrary native
plugins (and AI steps aren't deterministic), so Temporal-style replay can't
work. Persist each step's result and the run's position at step boundaries
(WF persistence points); on resume, skip completed steps and reuse their
recorded output.

## Phases (each needs the one before it)

- **0: run semantics.** A failed parallel step stops the run and cancels the
  steps running beside it. A placeholder that refers to an unknown or later step
  is a 400 at parse time; one that refers to a step that failed fails the
  dependent step. Never-run steps are marked `skipped` in `result[]`. A run
  that failed stays `failed` if it's cancelled afterwards. `timeout_ms` parses
  strictly. Per-run limits get their regression tests.
- **1: activity contract.** One ABI v3 bump (`rollback_with_control(params,
  output, control)`, an idempotency key and attempt number in `ExecutionControl`,
  an ABI fingerprint), workflow `inputs`/`outputs`, `run_job` params/outputs,
  step `retry` (`max_attempts`, backoff with jitter, `retry_on`; deadline and
  cancel aware), `sensitive` string inputs (never stored, masked), then
  `{{secrets.name}}` from a server-side provider (files, env, `/run/secrets`)
  through `IStepHost::secret()`, masked the same way (user decision: the next
  item after sensitive inputs; it is how scheduled jobs get secrets).
- **2: composite activities.** `sequence`, `parallel` (`completion: all|any|N`),
  `if`/`switch` (`when`), `foreach`, `while` (required `max_iterations`), and
  `try`/`catch`/`finally`. A safe one-pass expression language (no code). A
  recursive executor with path IDs (`2.then.0`); `max_steps` counts executed
  activities.
- **3: compensation scopes.** Per-block `compensation` or `compensate:` steps;
  completed inner scopes are confirmed and compensated in reverse when an
  outer scope fails; late successes are compensated; rollback has its own
  deadline and can be cancelled.
- **4: durable execution.** Per-step checkpoints (`migrate_schema()`), resume at
  start when the next step is idempotent or keyed (otherwise `interrupted`); a
  `wait` activity: status `waiting`, frees its RunQueue slot, resumed by
  `POST /api/runs/{id}/signals/{name}`; a durable `delay` fired by the
  scheduler; a definition snapshot per run; the cron overlap/misfire policy.
  A run with `sensitive` inputs can never resume (its values are never
  stored): it stays `interrupted` and is started again (user decision).
- **5: tracking and designer.** `GET /api/runs/{id}/events` (SSE), `/metrics`,
  an audit log, editing nested blocks in the dashboard, and a live run view.
- **Later:** Flowchart (a `depends_on` DAG), StateMachine (built on signals).

### Optional track: AI activities

**Spec for AI 1 and AI 3: `docs/ai-steps.md` (accepted 2027-01-02).** Where the
notes below differ, the spec wins: three adapters (OpenAI uses Responses), both
steps built into the server, agent tools are saved jobs only.

An AI step is an activity like any other: validated inputs and output, a
budget, and an output recorded once and never regenerated on resume.

**Provider-neutral by user requirement:** AI activities must support Claude,
OpenAI, local models (Ollama) and all the major clouds (Amazon Bedrock, Google
Vertex AI, Azure OpenAI / Microsoft Foundry, Claude Platform on AWS). No
provider is special in the engine or in definitions.

- **AI 1 (after 0):** a bundled `ai` command that sends one model request
  through a provider adapter.
  - **Profiles:** providers are server-side profiles,
    `ai.providers.<name>: {type, base_url, model, credentials}`, with keys taken
    from env or files. A step names a profile (`provider: local`) and may
    override only the model. Base URLs and keys never come from definitions
    (that would open SSRF and leak secrets).
  - **Two protocol adapters** behind one interface:
    - Anthropic Messages: Claude API, Claude Platform on AWS, Foundry.
    - OpenAI-compatible: OpenAI, Azure OpenAI, Ollama's `/v1`, vLLM, LM Studio.
  - **Normalized result:** `text`, `json`, `stop` (end | max_tokens | refusal |
    tool_use), `usage` (input/output tokens), `provider`, `model`.
  - **Structured output:** Orcha validates `output_schema` itself on every
    provider, and also uses the provider's native structured output where it
    has one.
  - **Missing capability:** a profile that lacks one (tools, structured output)
    fails the step at start with a clear message. Never fall back silently.
  - **Transport:** raw HTTP over `commands/HttpClient.hpp`, streamed under
    `control.remaining()`, cancellable.
  - **Failures:** a refusal or max_tokens stop fails the step.
  - **Provider docs:** for each adapter, use that provider's current docs for
    model names and request fields. For the Claude adapter, load the
    `claude-api` skill. Don't write request shapes from memory.
- **AI 1b (after AI 1):** native cloud authentication:
  - Bedrock: SigV4 signing (OpenSSL), credentials from env, a profile or an
    instance role.
  - Vertex: OAuth tokens from a service account or ADC (RS256 JWT exchange,
    refreshed before expiry).
  - Azure: API key or Entra ID token.

  Each provider family is tested against a local fake endpoint that checks the
  signature or token.
- **AI 2 (after 1 and 2):** branching on structured output, a per-run token
  budget enforced like the output limits (`StepFailure::Limit`), `retry` on
  429/529 overloads (never on refusals).
- **AI 3 (after 2):** an `agent` step: a tool-use loop whose tools are
  allowlisted Orcha commands, each run by the engine as a child activity
  (deadline, limits, breakers, cancel). Fail closed on a command that isn't on
  the allowlist; tool results are untrusted text. Bounded by `max_turns` and
  the token budget.
- **AI 4 (after 4):** checkpointed AI output; optionally a Managed Agents
  session waiting on a bookmark; propose → `wait` for approval → apply.
- **AI 5 (after 5):** draft a definition from a description in the dashboard
  (it goes through `from_json` and the editor before saving); explain a
  failed run.

## Decisions (ask unless memory says they're settled)

Composite blocks before a DAG; `result[]` stays flat with path IDs (plus an
optional tree); parallel failure cancels the steps beside it by default; the
new `waiting` status; resume only for idempotent or keyed steps; ABI v3 once,
in Phase 1; whether to reject unknown definition keys; an agent loop of our own
(provider-neutral) vs a provider-hosted agent service as an option; provider
profiles in server config (recommended); the default token budget. Settled by
the user: AI activities support Claude, OpenAI, Ollama and the major clouds;
`sensitive` only on string inputs; `run_job` hands the parent real values
(masking happens where each run stores or reports); sensitive runs never resume;
`{{secrets.*}}` next after sensitive inputs; every Phase 2 and designer decision
in the two docs above (2026-12-21: `branches` key, block names encapsulated,
flat `result[]` with `path`, `max_executed_activities`, `finally` after user
cancel/deadline, strict keys on blocks, structured DOM designer). Record
each answer in memory when the user gives it.

## How each item ships

- New or changed keys: the `workflow-setting` skill, end to end (parse,
  semantics, YAML, dashboard, OpenAPI, README, tests). Routes: `http-endpoint`.
  Plugins (including `ai`/`agent`): `new-plugin`. Dashboard: `admin-ui`.
- Reviewers: `orchestration-reviewer` always; `concurrency-reviewer` for
  engine/queue threading; `architecture-reviewer` for ABI, API shape, security
  (AI egress, secrets, agent tool allowlists); `cpp-reviewer` on the diff;
  `admin-ui-reviewer` for UI.
- Tests that fail without the change; sanitizers for engine changes;
  `server-smoke` for user-visible behaviour. One focused commit per fix
  (`ship` skill); keep CLAUDE.md "Contracts" and the README in step.
- Afterwards, update the roadmap memory note: what landed (commit), what's
  next, and any decision the user made.
