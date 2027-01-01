# Composing workflows visually (WF designer parity): assessment

Status: **direction settled 2026-12-21** (all recommendations taken). D1 shipped with Phase 2a;
**D2 shipped** (`agent/designer_embedded.hpp`, served at `GET /admin/designer.js`;
completions come from `scopes` on `POST /api/definitions/validate`). Roadmap placement:
nested editing is Phase 5; this note proposes starting parts earlier, next to
Phase 2 (`wf-phase2-composite-activities.md`).

## 1. What WF's designer gives

The rehosted WF designer is a *structured* editor, not a free-form graph:
- Activities nest visually. A Sequence is a vertical box of children. If
  shows Then and Else side by side. Parallel shows its branches as columns.
  TryCatch has Try, Catches and Finally panes. ForEach and While wrap a body.
- A toolbox to drag activities from, drop targets between children, and a
  property grid for the selected activity.
- Argument and variable panels, with an expression editor that validates.
- Validation errors shown on the activity that has them.
- At run time (debugging, tracking), the current activity is highlighted.

Only Flowchart and StateMachine are free-form graphs, and those are later
phases here too.

## 2. Where the dashboard is today

Source: `agent/dashboard_embedded.hpp` (one vanilla HTML/JS page, about 213 KB,
no build step, no external assets; rules in the `admin-ui` skill).

| WF designer piece | Orcha today |
|---|---|
| Activity canvas | **Visual builder**: a flat list of step cards with add, delete and move up/down (no drag) (`:2296-2559`) |
| Toolbox | Command dropdown filled from `/api/plugins` (`loadManifests`, `:2296`) |
| Property grid | Parameter forms built from manifest `parameters` (`renderParamField`, `:2461`): bool, int, object, text. `double`, `array` and the JSON `schema` are not used. Raw JSON for commands without a manifest |
| Step settings | `parallel`, `timeout_ms` and `retry` shown as read-only chips ("edit in JSON"); workflow `rollback` and `circuit_breaker` have controls |
| Arguments/variables | None. `inputs`/`outputs` are edited in JSON/YAML only |
| Expression editor | None (placeholders are typed into text fields) |
| Validation on activities | None. The server validates only on save (`JobRoute::validate`), returning a single 400 message |
| Diagram | Read-only **Canvas flow chart** (`:2914-3063`). Edges come from placeholder references only. Nodes can be dragged; positions are not saved. Run status colours come from `result[]` |
| Run tracking | Polling every 1-3 s (`watchJob`, `:2130`); no streaming |
| Round trip | Three tabs (Visual, JSON, YAML) over one JSON text. YAML is converted on the server. Unknown fields survive (`editorDefExtra`, `step.extra`) |

Gaps that matter for nesting:
1. The builder and the flow chart both assume a flat list of `command`
   steps. Once Phase 2 lands, a block item would show as a broken card.
2. There is no validation the designer can call while editing, and errors
   carry no location.
3. The canvas has no text alternative or keyboard access (the admin-ui
   reviewer requires both).

## 3. Options

**A. Structured block editor (WF-style) — recommended.**
Render the activity tree as nested DOM boxes, one component per kind (§2.2
of the Phase 2 spec). Sequence is a vertical stack, `if` two columns,
`branches` N columns, `try` three panes, and loops a framed body. Children are
added from a toolbox ("+" between items, plus HTML5 drag and drop), moved
with buttons or the keyboard, and edited in a side property panel that reuses
`renderParamField`.
- Maps 1:1 to the JSON tree: no layout to store, and lossless round trips
  with the JSON/YAML tabs.
- DOM, not canvas: accessible and keyboard-operable as it is, and it fits
  the vanilla, no-build rules.
- Grows from the existing builder rather than replacing it.

**B. Free-form node graph (n8n / Node-RED style).**
Boxes and wires on a canvas.
- It does not fit the model: blocks are trees with scopes, and a graph
  editor would let users draw wiring the engine cannot run.
- It needs stored coordinates (a `ui` key in definitions).
- Accessibility on canvas is hard.
- Right for the later Flowchart (`depends_on` DAG), not for Phase 2 blocks.

**C. Diagram only.** Extend the flow chart to draw nested containers and keep
editing in JSON/YAML. This is cheap, but it is not composing.

Recommendation: **A for editing, plus the flow chart extended as the run view**
(containers, a status per path). Keep B in reserve for the Flowchart phase.

## 4. Server support the designer needs

1. **`POST /api/definitions/validate`** (admin): runs `from_json` and returns
   every error found with its `path` (`steps[2].then[0].params`). It also
   returns the names visible at each path, so the expression and placeholder
   fields can offer completions. This keeps one source of truth: the designer
   never re-implements validation in JS. It needs `from_json` errors to carry
   a path, which the Phase 2 parser should produce anyway.
2. **Expression check**: the same endpoint validates `if`/`switch`/`foreach`/
   `while` expressions as they are typed (debounced).
3. **Parameter schemas**: use the `CommandParameter::schema` and `double`/
   `array` types in forms. Expose command metadata (not only manifests) so a
   plugin without a manifest still gets a form.
4. **Run view by path**: `result[].path` (Phase 2) drives highlighting.
   Polling is enough until Phase 5's SSE (`/api/runs/{id}/events`).

## 5. Building it in slices

| Slice | With | Contents |
|---|---|---|
| D1 | Phase 2a | Builder shows block items as read-only nested cards and preserves them; run detail indented by `path`; flow chart collapses blocks into one node per top-level item; the validate endpoint with paths |
| D2 | after 2c (done) | Editing blocks: toolbox, nested drop targets, property panel per kind, expression fields with server validation and completions, `inputs`/`outputs` panel |
| D3 | Phase 5 | Live run overlay on the designer (SSE), flow chart with nested containers, keyboard/text alternative for the chart |
| D4 | Phase 4+ | "Debugging": a run paused at a `wait` shown on its activity, signal buttons |

Size: D2 is the bulk, probably 1500-2500 lines of JS/CSS. The page is already
213 KB in one raw string. Recommend splitting the designer into its own
embedded asset (for example `GET /admin/designer.js`) to keep it reviewable;
still no build step.

## 6. Decisions (settled 2026-12-21: all as recommended)

1. D1 starts alongside Phase 2a; the rest follows the slices in §5.
2. The designer is the structured editor (A); the free-form graph (B) is kept
   for the future Flowchart.
3. The designer ships as its own embedded asset (e.g. `GET /admin/designer.js`),
   still with no build step.
