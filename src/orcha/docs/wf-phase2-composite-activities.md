# WF parity, Phase 2: composite activities (semantics spec)

Status: **decisions settled 2026-12-21** (the user took every recommendation); not implemented. Items marked
**[decided]** record the choice and the alternative not taken.

Phase 2 turns a workflow's flat `steps` list into a tree of activities, like
WF's Sequence, Parallel, If, Switch, ForEach, While and TryCatch, without WF's
plumbing (XAML, C#/VB expressions). Prerequisites (Phases 0–1) have landed.

## 1. Goals and non-goals

Goals:
- Branching, loops, structured parallelism and error handling inside one
  definition, in JSON and YAML.
- **Every existing definition runs exactly as today**: same results, same
  `result[]` indexes, same idempotency keys, same errors.
- Everything checkable is checked at parse time (`from_json` → 400), like
  placeholders today.
- A run stays bounded: steps, iterations, threads, output bytes, time.

Non-goals (later phases): scoped compensation (Phase 3), resume/checkpoints,
`wait`/`delay` (Phase 4), editing nested blocks visually (Phase 5, see
`wf-visual-designer.md`), a `depends_on` DAG / Flowchart, StateMachine.

## 2. Activity model

An item of any step list is an **activity**. Its kind is decided by exactly
one *kind key*:

| Kind key | Activity | WF |
|---|---|---|
| `command` | a command step (today's step) | CodeActivity |
| `sequence` | run a list in order | Sequence |
| `branches` | run lists concurrently, finish per `completion` | Parallel |
| `if` | choose `then` or `else` | If |
| `switch` | choose a case by value | Switch |
| `foreach` | run a body per array item | ForEach / ParallelForEach |
| `while` | run a body while a condition holds | While / DoWhile |
| `try` | run with `catch` and `finally` | TryCatch |
| `fail` | fail with a message | Throw / Rethrow |

**An item with `command` is always a command step**, whatever other keys it
carries: stored jobs are re-parsed on every run (`JobService::execute`) and
unknown step keys are ignored today, so a stored command step that happens to
carry `if` or `try` (e.g. kept by the editor in `step.extra`) must keep
running. Only an item without `command` is read as a block, and there two
block kind keys are a 400. An item with neither still fails at run time with
"not found", as today (§10).

**Common keys** on every activity: `name`, `timeout_ms`, `parallel`
(`true` = start it and go on to the next item, exactly as today),
`description`. `retry` is allowed on `command` only in Phase 2: retrying a
block would re-run steps that already succeeded **[decided 2026-12-21:
command-only now; block retry later, once Phase 3 defines what a re-run block
compensates]**.

Why `branches` and not a `parallel` block: `parallel` is already a boolean on
steps. A key that is a flag on one item and a block on another would be a trap
in YAML and in the editor **[decided 2026-12-21: `branches`]**.

### 2.1 Syntax

JSON:

```json
{
  "name": "deploy",
  "inputs": {"env": {"type": "string"}, "hosts": {"type": "array"}},
  "steps": [
    {"name": "check", "command": "http_request", "params": {"url": "https://ci/api/status"}},
    {"if": "steps.check.output.status == 200",
     "then": [
       {"name": "each_host", "foreach": "inputs.hosts", "max_parallel": 4, "steps": [
         {"command": "shell", "params": {"cmd": "deploy.sh {{loop.item}}"}, "retry": {"max_attempts": 3}}
       ]}
     ],
     "else": [{"fail": "CI is not green ({{steps.check.output.status}})"}]},
    {"try": [
       {"name": "smoke", "command": "http_request", "params": {"url": "https://{{inputs.env}}/health"}}
     ],
     "catch": [
       {"command": "slack", "params": {"text": "smoke failed: {{error.message}}"}},
       {"fail": "{{error.message}}"}
     ],
     "finally": [{"command": "shell", "params": {"cmd": "cleanup.sh"}}]}
  ]
}
```

YAML (expressions must be quoted, see §3.5):

```yaml
steps:
  - name: fanout
    branches:
      - name: eu
        steps:
          - command: http_request
            params: {url: "https://eu.example/ping"}
      - steps:
          - command: http_request
            params: {url: "https://us.example/ping"}
    completion: any
  - switch: "inputs.region"   # (a branches block's output is an array, §4.2)
    cases:
      - when: eu
        steps: [{command: shell, params: {cmd: "eu.sh"}}]
      - when: [us, ca]
        steps: [{command: shell, params: {cmd: "na.sh"}}]
    default:
      - fail: "unknown region"
  - name: wait_ready          # poll until the job reports done, at most 30 times
    while: "steps.status.output.state != 'done'"
    test: after               # checked after each iteration: the body's names are visible
    max_iterations: 30
    steps:
      - command: shell
        params: {cmd: "sleep 10"}
      - name: status
        command: http_request
        params: {url: "https://ci/api/job/{{inputs.job}}"}
```

### 2.2 Each kind

- **`sequence`**: `{"sequence": [activities]}`. Runs the list (§4). Useful as
  the scope of a `timeout_ms`, a `parallel: true` group, or a `try` body.
- **`branches`**: `{"branches": [branch, ...], "completion": "all" | "any" | N}`.
  A branch is a list of activities, or `{"name": ..., "steps": [...]}`.
  1–64 branches **[decided 2026-12-21]**. `completion` defaults to `all`; `N` is an
  integer 1..branch count. See §5.2.
- **`if`**: `{"if": expr, "then": [...], "else": [...]}`. `then` required,
  `else` optional (absent = nothing runs, the block succeeds). `else if` is an
  `if` inside `else`.
- **`switch`**: `{"switch": expr, "cases": [{"when": literal | [literals],
  "steps": [...]}, ...], "default": [...]}`. The first case with a `when`
  equal (§3.3) to the value runs; else `default`. With no match and no
  `default` the block **fails** (`Validation`, `switch: no case matches`), as
  Step Functions' Choice does, so a typo in a value cannot silently skip
  work; write `default: []` for "nothing to do" **[decided 2026-12-21 after
  review; replaces the earlier "succeed"]**. Literals must be scalars, and no
  literal may appear in two cases (400).
- **`foreach`**: `{"foreach": expr, "steps": [...], "max_parallel": 1}`. The
  expression must give an array (else the block fails, `Validation`). The body
  runs once per item; `{{loop.item}}`, `{{loop.index}}` (0-based). Iterations
  run in order when `max_parallel` is 1 (default), else up to `max_parallel`
  at once (1..`workflow.max_parallel_steps`, 400 above it). Items are taken
  from the array as evaluated once at block start.
- **`while`**: `{"while": expr, "max_iterations": N, "test": "before" |
  "after", "steps": [...]}`. `max_iterations` is required (1..100000).
  `test: before` (default, WF While) evaluates before each iteration; `after`
  (WF DoWhile) evaluates after each, and there the body's step names refer to
  the iteration just finished. Reaching `max_iterations` with the condition
  still true fails the block (`Limit`, catchable) **[decided 2026-12-21:
  fail; alternative: end the loop quietly]**.
- **`try`**: `{"try": [...], "catch": ..., "finally": [...]}`. At least one
  of `catch`, `finally`. `catch` is a list (catches every catchable failure)
  or `{"on": [kinds], "steps": [...]}` (catches only those kinds:
  `command`, `validation`, `not_found`, `circuit_open`, `timeout`, `limit`;
  non-empty, no repeats, 400 otherwise). See §5.4.
- **`fail`**: `{"fail": "message with {{placeholders}}"}`. Fails with that
  message (failure kind `Command`; it is not a command, so no breaker, no
  retry). Used to reject data and to rethrow in `catch`.

## 3. Expressions

A small, safe expression language for `if`, `switch`, `foreach` and `while`.
No code, no I/O, no assignment, no loops, no user-defined functions.
**One pass**: an expression is parsed once at `from_json` and evaluated
against values; values are never re-parsed as expressions or placeholders.

### 3.1 Grammar

```
expr    := or
or      := and ("||" and)*
and     := not ("&&" not)*
not     := "!" not | cmp
cmp     := value (("==" | "!=" | "<" | "<=" | ">" | ">=" | "in") value)?
value   := literal | path | call | "(" expr ")"
literal := null | true | false | number | 'string' | "string"
path    := root ("." ident | "[" integer "]")*
root    := inputs | steps.<name>.output | step<N>.output | loop | loops.<name> | error
call    := len(value) | exists(path) | contains(value, value)
           | starts_with(value, value) | lower(value) | upper(value)
```

No arithmetic in Phase 2: loops count with `loop.index`
**[decided 2026-12-21: none now; add `+ - * / %` later if asked]**.

### 3.2 Roots

Same names as placeholders, without braces: `inputs.x`,
`steps.<name>.output...`, `step<N>.output...` (N counts top-level items from 1,
as today), `loop.item`, `loop.index`, `loops.<name>.item|index` (an enclosing
loop by name), `error.message|failure|path` (in `catch` only).
`secrets.*` and `sensitive` inputs are not allowed in expressions (400):
which branch ran is recorded, so branching on a secret would leak it a bit at
a time.

### 3.3 Types and evaluation

- JSON types, never coerced: `"3" == 3` is false; `<` etc. need two numbers or
  two strings (else the block fails, `Validation`, naming the types, never the
  values).
- `==`/`!=` compare JSON values deeply; numbers compare by value (`1 == 1.0`
  is true). `in`: an element of an array, or a substring of a string.
- `len` counts array elements, object keys, or a string's Unicode code points.
  `lower`/`upper` change ASCII letters only.
- Conditions (`if`, `while`) must give a boolean; anything else fails the
  block. No truthiness: `if: "steps.x.output.items"` is an error, write
  `len(...) > 0`.
- A path to a missing field, or into a step that did not succeed or did not
  run, fails the block (`Validation`), like placeholders. `exists(path)` is
  the only way to test for presence and never fails.
- `&&` and `||` short-circuit, so `exists(a) && a.b == 1` is safe.
- Bounds: expression text ≤ 1024 bytes, nesting ≤ 32, string results of
  `lower`/`upper` held to the step output limit.

### 3.4 Parse-time checks

At `from_json`: syntax; that every `steps.<name>`/`step<N>` is visible from
the expression (§4.3); that `inputs.x` is declared (when `inputs` is);
`loop`/`loops.<name>` only inside such a loop; `error` only in `catch`.

### 3.5 YAML

Expressions are strings. In YAML, quote them: a plain scalar starting with `!`
is a tag, one starting with `'` or `"` is a different string, and `#` after a
space starts a comment. The README and the editor always emit quoted
expressions; `json_to_yaml()` already quotes where needed and verifies the
round trip.

## 4. Lists, scope and data flow

### 4.1 Running a list

Every list (the top level, `then`, a branch, a loop body, ...) runs like the
top-level list today:
- Items start in order. A `parallel: true` item is started and the list goes
  on; a later item that references it waits for it.
- **Structured join**: a list ends only when all its items, including
  `parallel: true` ones still running, have ended. No activity outlives the
  block that started it.
- The first failure in a list stops the list (its scope, §5.1): items still
  running in it are cancelled, later ones are skipped, and the failure goes up
  to the enclosing activity.

### 4.2 Block output

A block's `output` is computed from its children, never by a command:
- `sequence`, `if`, `switch`, `try`: the output of the last item, in list
  order (not completion order, so a trailing `parallel: true` item counts),
  that ran in the path taken (for `try`: from `try`, or from `catch` when it caught);
  `null` if nothing ran.
- `foreach`: an array, one entry per item, each the last output of that
  iteration.
- `while`: the last output of the last iteration (`null` for none).
- `branches`: an array, one entry per branch (`null` for a branch that did not
  finish).

It is not stored a second time (§6): it is assembled when referenced.

### 4.3 Names and visibility (lexical scope)

- An activity can reference named activities that come **before it in its own
  list**, and those before any enclosing block in the enclosing lists (like
  variables in nested blocks).
- **Names inside a block are not visible outside it**. Outside, use the block's
  own name or `step<N>` and its output (§4.2). A name inside a branch may not
  have run, and one inside a loop ran many times, so letting it out would be
  ambiguous **[decided 2026-12-21: encapsulation]**.
- In a loop body, names mean this iteration's activities.
- `catch` and `finally` see the enclosing scope, `error` (in `catch`), and
  **the `try` body's names** (decided after review), so `finally` can clean up
  what `try` created. Such a step may not have run or succeeded: test it with
  `exists(steps.x)` (`{"if": "exists(steps.vm)", "then": [...]}`); a
  placeholder or path into one that did not succeed fails the activity, as
  any reference to a failed step does. Names *inside* nested blocks of the
  `try` body stay invisible.
- Names may repeat as today (a reference binds to the nearest earlier one).
- `{{step<N>...}}` counts top-level items only (blocks count as one item).
  Inside blocks, use names.
- `{{loop.*}}`, `{{loops.<name>.*}}`, `{{error.*}}` are new placeholder roots,
  allowed where the expression roots are (§3.4).
- **No reference to an enclosing activity** (400): `{{step3...}}` inside item
  3, or a `while` condition or body naming its own loop, would wait for itself
  (§4.4).
- **Resolution runs against a per-scope view**, never the flat `result[]`:
  today `{{stepN}}` indexes the whole result list and names bind by a reverse
  scan of every entry (`PlaceholderResolver`), which with nested entries would
  bind to another branch or iteration. The resolver gets the visible names →
  results of the current scope chain.
- Workflow `outputs` may refer to top-level items (by name or `step<N>`) and
  inputs only, as the top-level scope sees them.

### 4.4 Dependencies across scopes

An item's dependencies are all the references in its whole subtree that point
at earlier items of its own list, so a block waits for a `parallel: true`
sibling that something deep inside it uses. References that point further out
are already resolved by the time the enclosing block started (its own
dependencies).

## 5. Semantics

### 5.1 Failure, scopes and cancellation

- Each list runs in a **cancellation scope**: a stop source chained to its
  parent's. A failure stops the scope it happened in, then fails the enclosing
  block, which fails its own list, and so on up to a `try` that catches it or
  to the run. The run-level contract ("the first failure ends the run, siblings
  are cancelled with `Cancelled: step N failed`") is this rule at the top.
- An **outside cancel** (user, shutdown, the parent run of a nested `run_job`)
  stops every scope at once and is never caught.
- The run's `error_message` is the first failure that reached the run. A
  failure absorbed on the way (caught by `try`, tolerated by `completion`) is
  recorded on its activity but is not the run's error.
- **The run succeeds when its root list succeeds**, not when every
  `result[]` entry does (today: `all_of(step_results, success)`). With blocks,
  caught failures and cancelled losing branches leave failed entries in a
  successful run. `outputs` are evaluated when the root list succeeded. For a
  flat definition the two rules give the same answer.
- Labels: as today, a failure counts as a cancel only if the stop came before
  the command returned and it saw the stop. Activities cancelled because a
  sibling won (`completion: any|N`) say `Cancelled: branch K completed`; they
  are not failures.

### 5.2 `branches` completion

With `C` branches and `completion` `N` (`all` = C, `any` = 1):
- The block **succeeds** as soon as N branches succeeded; the rest are
  cancelled.
- It **fails** as soon as success is impossible (failed > C − N), with the
  first branch failure's error; the rest are cancelled.
- So `all` fails on the first failure (today's `parallel` behaviour), and
  `any` tolerates failures until every branch failed.
- Branches stopped because the block ended get `Cancelled: ...` labels and
  their completed steps stay completed (for run-level rollback, §5.6).

### 5.3 Timeouts

- `timeout_ms` on any block: its effective deadline is the earlier of its own
  and the enclosing one, and the engine records **which one binds** at every
  level (today it does this once, `run_deadline_binds`).
- When the **block's own** deadline passes, the block's scope is stopped and
  the block fails with `Timeout` (`Block 'name' timed out after N ms`),
  catchable by an enclosing `try`.
- When an **enclosing** deadline binds, the failure belongs to that enclosing
  block (or to the run): the inner block does not report a catchable timeout
  of its own.
- The run's deadline (and a calling step's deadline for `run_job`) is not
  catchable: it ends the run, as today.
- A step's own `timeout_ms` is catchable, and retried under `retry`, as today.
  A step cut off by a block's or the run's deadline is **not retried**
  (`own_deadline_timed_out` is true only when the step's own limit bound).

### 5.4 `try` / `catch` / `finally`

- **Catchable**: `Command` (including `fail`), `Validation`, `NotFound`,
  `CircuitOpen`, `Timeout` of a step or block inside the `try`, and `Limit`
  of a step's own output.
- **Not catchable**: outside cancel, the run's or calling step's deadline,
  the run-wide output budget (`max_run_output_bytes`), `max_steps` /
  executed-activity limits. These end the run.
- **Nothing is caught once the `try`'s scope or an enclosing one has been
  stopped** (a sibling failed, a branch won, a block deadline, an outside
  cancel). A command that ignores the stop and returns an error is then not a
  catchable `Command` failure; `catch` never runs in a stopped scope.
- When the `try` body fails with a catchable failure: its scope is stopped
  (siblings cancelled, rest skipped), then `catch` runs with `{{error.message}}`,
  `{{error.failure}}` (`command|validation|not_found|circuit_open|timeout|limit`)
  and `{{error.path}}`. If `catch` succeeds, the block succeeds (output: the
  catch's). If it fails, the block fails with the catch's failure.
- Without `catch`, the failure is not caught (`finally` still runs).
- With `catch: {on: [...]}`, a failure of another kind is not caught: it goes
  up as if there were no `catch` (`finally` still runs).
- **`finally`** runs after `try` (and `catch`) on success, failure and caught
  failure. If `finally` fails, the block fails with its failure (the earlier
  failure, if any, is appended to the message). If `finally` succeeds after an
  uncaught failure, the block fails with that failure.
- **`finally` under cancel** [decided 2026-12-21]: `finally` runs after a
  user cancel and after the run's deadline (like rollback after a user cancel
  today), with a fresh scope and its own budget, `finally_timeout_ms`
  (default 30000, ≤ 300000), but not on shutdown (shutdown skips rollback
  today, too). Alternative: `finally` runs only when the run is not stopping,
  which is simpler but drops cleanup exactly when it matters.
  Refined after review (same decision, cases it left open):
  - `finally` runs in a **detached scope** (not stopped by the enclosing stop;
    Temporal's non-cancellable scope, Argo's `onExit`) after **every** kind of
    stop except shutdown: user cancel, run deadline, and stops from inside the
    run (a sibling failed, a branch won, a block deadline). A shutdown during
    a `finally` stops it.
  - **One run-wide cleanup window**: once the run is stopping, every `finally`
    that runs shares a single window of `workflow.cleanup_timeout_ms`
    (default 30000) from the stop; a `finally_timeout_ms` can only shorten its
    own share. Without this, nested `finally` blocks in loops would add up
    without bound. Outside a stop, `finally` runs under the normal deadlines.
  - In a nested `run_job`, the window never extends past the calling step's
    deadline.
  - Order on a failing or cancelled run: `finally` blocks (innermost first, as
    the stop unwinds), then run-level rollback (§5.6).

### 5.5 Loops

- An iteration's failure fails the loop (unless caught inside the body). With
  `max_parallel` > 1, running iterations are cancelled and no new one starts.
- `foreach` over `[]` runs nothing and succeeds (output `[]`).
- Every executed activity counts against the run's limits (§7).

### 5.6 Rollback (run-level `rollback` strategy)

Phase 2 keeps the run-level strategy and makes it see the tree:
- When the run fails or is cancelled by the user, every command activity that
  succeeded, wherever it is (any branch, iteration, `try` body), is rolled
  back in reverse completion order, as today.
- **Except activities in `catch` and `finally`** (decided after review):
  they are the workflow's own error handling and cleanup, and rolling them
  back would undo a compensation `catch` already did, or the cleanup
  `finally` did. They are listed with `rollback: {"status": "skipped",
  "message": "in catch/finally"}`.
- A caught failure triggers nothing: the run goes on.
- Steps in untaken branches never ran and are not rolled back.
- Blocks have no rollback of their own until Phase 3 (scoped compensation,
  confirm on success, compensate late successes).

### 5.7 Nested `run_job`

Unchanged: inline, in the parent's slot, inheriting deadline and cancel, its
own per-run limits. Inside a loop, each iteration's `run_job` is its own
nested run.

## 6. Run result

- `result[]` **stays flat** **[decided 2026-12-21: flat, as the roadmap
  proposes; an optional `result_tree` later]**. Entries are in definition
  order, depth first, iterations in index order (deterministic, whatever ran
  first).
- **A definition without blocks produces exactly today's `result[]`**: one
  entry per step, same fields, `step` = 0-based index.
- New field `path` on every entry when the definition has blocks. Path
  grammar: list indexes (0-based) joined with `.`, each list named by the key
  that holds it in the definition, and iterations as `@k`:
  - `2` – top-level item 2
  - `2.then.0`, `2.else.1`, `2.cases.1.steps.0`, `2.default.0`
  - `2.sequence.0`
  - `2.branches.1.steps.0` (a branch written as a bare list: `2.branches.1.0`)
  - `3.steps@4.1` – loop at item 3, iteration 4, body item 1
  - `5.try.0`, `5.catch.0`, `5.finally.0`
  Error messages use the same grammar (`Activity 2.then.0: ...`), with the
  JSON location beside it (`steps[2].then[0]`).
- A block's entry comes **before** its children's.
- Blocks get an entry too: `{"path", "kind", "name", "success",
  "error_message", ...}` plus kind fields: `branch` (`then|else|null`, case
  index or `default`), `iterations`, `completed_branches`, `caught: true`.
  No `output` (it is derived, §4.2).
- Lists that ran: activities not reached are listed `skipped: true` with the
  reason (as today). Lists that never ran (untaken branches, iterations not
  started) are not listed.
- `step` (0-based) stays on top-level entries only.
- The dashboard's run view and the flow chart read `path` (§9).

## 7. Limits

- `workflow.max_steps` keeps its meaning for flat workflows and becomes "the
  number of activities in the definition, blocks included", checked before
  anything runs.
- New `workflow.max_executed_activities` (default 10000): activities started
  in one run, loops and branches included; passing it fails the run (not
  catchable). A `while` whose `max_iterations` × body size can never fit is a
  400 at parse time. Each nested `run_job` has its own count, as with other per-run
  limits **[decided 2026-12-21: a new key; the roadmap's "max_steps counts
  executed activities" would cap every loop at 500 by default]**.
- Output bytes (`max_step_output_bytes`, `max_run_output_bytes`) unchanged;
  loop outputs count, block outputs (derived) do not.
- **Concurrency** (revised after review; an inline fallback would serialise
  work that must overlap, e.g. a `parallel: true` server and the tests that
  call it, or a `completion: any` race):
  - A *strand* is a `parallel: true` item, a branch, or a `foreach` iteration
    run beside others. Each strand is its own thread of execution.
  - `max_parallel_steps` limits **commands executing at once** in a run, not
    strands (as Argo's `parallelism` counts pods). A command outside the
    main strand takes a slot while it executes (its retry backoff keeps it,
    as today) and frees it when it returns. The main strand's commands take
    none, so a flat workflow behaves exactly as today.
  - **Blocks never hold a slot**, so a block waiting in a join can never
    block the children it waits for: no deadlock, no inline fallback. A
    command waiting for a slot waits on the scope's stop token and deadline.
  - **Strands are bounded structurally**: `max_strands` = the number of strands
    the definition can have alive at once (`branches` count, `foreach`
    `max_parallel`, `parallel: true` items, multiplied down nested blocks).
    It is computed at parse time and must be ≤ `workflow.max_strands`
    (new key, default 64); a definition above it is a 400.
  - Nested `run_job` runs get their own limits (as all per-run limits do), so
    threads across a 16-deep nesting can still multiply. This is the case
    today with `parallel: true` too; noted, not changed in Phase 2.

## 8. Idempotency keys

- Top-level command steps keep today's key input (`index + 1`), so existing
  keys do not change.
- Every command activity in a nested run keeps its own `executed_params`
  entry for rollback, keyed by path (today a vector indexed by step).
- Nested command activities use their path (`3.steps@4.1`) in place of the
  index: stable across attempts and restarts while the definition is
  unchanged. Rollback keeps its own purpose.
- Known issue carried over (roadmap leftovers): nested `run_job` keys change
  when the parent step retries.

## 9. Dashboard (Phase 2 scope)

Nested editing is Phase 5. Phase 2 must:
- **Preserve** block items in the visual builder. Today every step card
  assumes `command`; a block item must show as a read-only card ("if …, 2
  branches — edit in JSON/YAML") and survive a save untouched
  (`step.extra` already carries unknown fields).
- Show `path`-indented entries in run detail, with block entries (branch
  taken, iterations, caught).
- Flow chart: draw blocks as collapsed nodes (one node per top-level item)
  so it keeps working.

## 10. Compatibility and validation

- No new key on an existing definition ⇒ identical parse, run, result and
  keys.
- Unknown keys **[decided 2026-12-21]**: today unknown step keys are ignored. Reject unknown keys on the new block kinds (no existing definitions to
  break; a typo like `els` must not silently drop a branch), and keeping
  today's leniency on command steps and the top level for now.
- Stored jobs are re-validated on save only (`JobRoute::validate`); nothing
  stored today uses the new keys.
- Every message names the activity by path and JSON location (§6).

## 11. Edge cases

| # | Situation | Outcome |
|---|---|---|
| 1 | `if` condition refers to a step that failed earlier | Can't happen: that failure already ended the list. If the step was in a caught `try`, it is not visible (§4.3) |
| 2 | `if` condition evaluates to a non-boolean | Block fails, `Validation`, message names the type |
| 3 | `switch` value matches no case, no `default` | Block fails, `Validation` (`switch: no case matches`); `default: []` makes it a no-op |
| 4 | `foreach` expression is not an array | Block fails, `Validation` |
| 5 | `foreach` `max_parallel: 4`, iteration 2 fails | Running iterations cancelled (`Cancelled: iteration 2 failed`), no new ones; block fails |
| 6 | `while` reaches `max_iterations` | Block fails, `Limit` (catchable) |
| 7 | `branches` `any`, branch 0 fails, branch 1 succeeds | Block succeeds; branch 0's failure recorded on its entries, not the run's error |
| 8 | `branches` `all`, branch 1 fails | Other branches cancelled; block fails with branch 1's error |
| 9 | `branches` `N=2` of 3, two fail | Fails at the second failure (success impossible); the third is cancelled |
| 10 | Step inside `try` times out (own `timeout_ms`) | Caught; `error.failure = timeout` |
| 11 | Run deadline passes inside `try` | Not caught; `finally` runs in the cleanup window (§5.4); run fails with the timeout |
| 12 | User cancels during `try` | Not caught; `finally` runs in the cleanup window; then rollback per strategy |
| 13 | Shutdown during `try` | Not caught; no `finally`, no rollback (as today) |
| 14 | `catch` itself fails | Block fails with the catch's failure; `finally` still runs |
| 15 | `finally` fails after a success | Block fails with the finally's failure |
| 16 | Block `timeout_ms` passes | Block's scope stopped, block fails `Timeout`, catchable outside |
| 17 | `parallel: true` item inside a branch still running when the branch's last item ends | Branch waits for it (structured join) |
| 18 | A failure in a `parallel: true` item inside `then` | Stops `then`'s scope; the `if` fails; that fails the run (or a `try` catches it) |
| 19 | Run fails after a caught failure | Rollback per strategy covers every succeeded command, inside `try` and `catch` too |
| 20 | Step with `retry` inside `foreach` | Each iteration's step retries on its own; only its final failure fails the iteration |
| 21 | `run_job` inside `branches` `any`, sibling wins | Nested run cancelled via inherited token; labelled `Cancelled: branch K completed` |
| 22 | Expression reads `secrets.x` | 400 at parse time |
| 23 | Reference to a name inside another block | 400 at parse time (not visible) |
| 24 | Loop runs past `max_executed_activities` | Run fails, not catchable |
| 25 | Command in a nested strand needs a slot, none free | Waits (stop- and deadline-aware); blocks hold no slot, so no deadlock (§7) |
| 26 | Flat definition, no blocks | Exactly today's behaviour, result and keys |
| 27 | A sibling of the `try` block fails while the `try` body runs | The `try` scope is stopped from outside: nothing is caught, `catch` does not run, `finally` runs detached |
| 28 | `try` inside `branches` `any`; another branch wins | Same as 27: no `catch`, `finally` runs detached, label `Cancelled: branch K completed` |
| 29 | Block with `timeout_ms: 60000` inside a run whose deadline is 10 s away | The run deadline binds: the run times out (not catchable); the block reports no timeout of its own |
| 30 | Step with `retry` cut off by its block's deadline | Not retried; the block fails `Timeout` |
| 31 | Stored command step that also carries an `if` key | Still a command step (an item with `command` is never a block), runs as today |
| 32 | `{{step3.output}}` used inside item 3 | 400: refers to an enclosing activity |
| 33 | `branches` `any` with failed and cancelled entries, winner succeeded | Run succeeds (root list succeeded); `outputs` evaluated |
| 34 | Definition whose `branches`/`foreach` could exceed `workflow.max_strands` | 400 at parse time |
| 35 | `catch: {on: [timeout]}`, a step in `try` fails with `not_found` | Not caught: goes up; `finally` runs |
| 36 | `finally` uses `{{steps.vm.output.id}}` from the `try` body, and `vm` failed | That `finally` step fails (failed reference); guard with `if: "exists(steps.vm)"` |
| 37 | Run fails after `catch` compensated | Rollback skips the `catch`/`finally` steps (`rollback.status: skipped`), undoes the rest |

## 12. Implementation sketch and slicing

Engine: replace the flat loop with a recursive `run_list(scope, list, path)`;
`Scope` = chained stop source, deadline, the visible names → results, and
the strand's slot. `run_attempt` stays as the leaf (gains the path). Results
go into one list sorted by path order at the end. The expression parser and
evaluator are a new file (`workflow/Expression.*`), fuzz- and limit-tested.

Ship in three slices, each usable on its own:
1. **2a**: the tree model and parser, paths in `result[]`, `sequence`, `if`,
   `switch`, `fail`, expressions, dashboard preservation and run view.
2. **2b**: cancellation scopes, block `timeout_ms`, `try`/`catch`/`finally`.
3. **2c**: `branches`, `foreach`, `while`, strands and the slot rule,
   `max_executed_activities`.

Each slice: `workflow-setting` end to end, `orchestration-reviewer`,
`concurrency-reviewer` (2b, 2c), sanitizers, `server-smoke`.

## 13. Review notes (orchestration review, 2026-12-21)

Folded in above, without changing a decision: the slot rule counts commands
and blocks hold no slot (§7, with the new `workflow.max_strands`); nothing is
caught in a stopped scope and `finally` runs detached in one run-wide cleanup
window (§5.4, `workflow.cleanup_timeout_ms`); only a block's own deadline is
catchable, and steps cut off by it are not retried (§5.3); run success is the
root list's outcome (§5.1); resolution through a per-scope view (§4.3); an
item with `command` is always a command (§2); no self-reference; one path
grammar; sensitive inputs banned in expressions; numeric equality and `len`
defined.

Raised as decisions and **adopted by the user on 2026-12-21** (applied above):
1. `switch` with no match and no `default` should fail, like Step Functions'
   Choice, so a typo in a value cannot silently skip work (§2.2; replaces decision 3).
2. `catch` filters (`catch: {on: [command, timeout], steps: [...]}`, like
   `ErrorEquals`), so `NotFound`/`Validation` typos are not swallowed (§2.2, §5.4).
3. Let `catch`/`finally` see the `try` body's names behind `exists()`, so
   `finally` can clean up what `try` created (§4.3; relaxes decision 6).
4. Exclude `catch`/`finally` steps from run-level rollback (rollback would
   undo cleanup or a compensation `catch` already did) (§5.6).

Noted for later: a `foreach` over `run_job` stores one run row per iteration
(retention churn); per-run limits multiply down nested `run_job`s (a budget
inherited from the parent); iteration-index idempotency keys can point at a
different item if the array changes between attempts (matters at Phase 4
resume).

## 14. Decisions (settled 2026-12-21: all as recommended)

1. `branches` as the parallel block's key (vs overloading `parallel`).
2. `retry` on command steps only in Phase 2.
3. `switch` with no match and no `default`: **fail** (changed after review; was succeed).
4. `while` at `max_iterations`: fail (rec.) or end quietly.
5. No arithmetic in expressions for now.
6. Names inside blocks invisible outside (rec.), except that `catch`/`finally` see the `try` body's names (after review).
7. `finally` runs after a user cancel and the run deadline with its own budget (rec.), not on shutdown.
8. `result[]` flat with `path` (rec.); tree later.
9. New `workflow.max_executed_activities` (rec.) vs `max_steps` counting executions.
10. Reject unknown keys on block kinds (rec.).
11. Cap of 64 branches.
12. `catch` filters by failure kind (`on:`) (after review).
13. `catch`/`finally` steps are not rolled back by run-level rollback (after review).
