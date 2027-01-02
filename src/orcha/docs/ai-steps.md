# AI steps: `ai` and `agent`, on any provider

Status: **accepted 2027-01-02** (all four decisions in section 10). Slice 1 (the
`ai` step with `openai_compatible`) is built; the README describes it.
Nothing is built yet; the slices are in section 8.
Roadmap: the AI track of `.claude/skills/wf-roadmap/SKILL.md` (AI 1 and AI 3).

## 1. Summary

Two new steps:

- **`ai`**: one request to a model. Text or checked JSON comes back.
- **`agent`**: a model works towards a goal by running **saved jobs** you list.

Each step names a **provider** that an admin has set up on the server: a local
Ollama, OpenAI, Claude, or any public service with an OpenAI-compatible API.
Changing provider means changing one name; the rest of the step stays the same.

With no provider configured, both steps fail with a clear message and Orcha
sends nothing anywhere.

## 2. Example

```yaml
inputs:
  service: {type: string}
steps:
  - name: investigate
    branches:
      - name: logs
        steps:
          - command: agent
            params:
              provider: local            # Ollama: the logs stay in your network
              goal: "Find out why {{inputs.service}} is failing."
              tools: [read-logs]         # saved jobs, nothing else
              output_schema:
                type: object
                required: [cause, evidence]
                additionalProperties: false
                properties:
                  cause: {type: string}
                  evidence: {type: string}
      - name: metrics
        steps:
          - command: agent
            params:
              provider: openai
              goal: "Check the last hour of metrics of {{inputs.service}}."
              tools: [query-metrics]

  - name: plan
    command: ai
    params:
      provider: claude
      prompt: "Choose one action for these findings: {{steps.investigate.output}}"
      output_schema:
        type: object
        required: [action, reason]
        additionalProperties: false
        properties:
          action: {enum: [restart, none]}
          reason: {type: string}

  - switch: "steps.plan.output.json.action"
    cases:
      - when: restart
        steps:
          - command: run_job
            params: {job: restart-service, arguments: {service: "{{inputs.service}}"}}
    default: []
```

The last step acts without asking anyone. Until `wait` exists (roadmap phase
4), a cautious version ends at `plan` and sends the proposal to Slack.

## 3. Providers

```yaml
ai:
  providers:
    local:
      type: openai_compatible
      base_url: http://localhost:11434/v1
      models: ["qwen3.8:latest", "glm-4.7-flash:latest"] # the first is the default
    openai:
      type: openai
      api_key_secret: openai_key         # a name in secrets.directory / secrets.env_prefix
      models: [<model>]
    claude:
      type: anthropic
      api_key_secret: anthropic_key
      models: [claude-opus-5-6]
```

| `type` | API | Use for |
|---|---|---|
| `openai_compatible` | Chat Completions | Ollama, and the public services below |
| `openai` | Responses | OpenAI |
| `anthropic` | Messages | Claude |

**Why OpenAI gets its own type.** The roadmap planned two adapters. That no
longer works: from GPT-5.4, Chat Completions refuses tool calls unless
reasoning is off, and some newer models take tools only through Responses
([OpenAI](https://developers.openai.com/api/docs/guides/migrate-to-responses)).
Other services still centre on Chat Completions, so both are needed.

**Public services**, all through `openai_compatible` with an API key:

| Service | `base_url` | Source |
|---|---|---|
| Google Gemini (beta) | `https://generativelanguage.googleapis.com/v1beta/openai` | [Google](https://aistudio.google.com/docs/openai) |
| Amazon Bedrock | `https://bedrock-runtime.<region>.amazonaws.com/openai/v1` | [AWS](https://docs.aws.amazon.com/bedrock/latest/userguide/inference-chat-completions-mantle.html) |
| Azure OpenAI | `https://<resource>.openai.azure.com/openai/v1` | [Microsoft](https://learn.microsoft.com/azure/developer/ai/how-to/switching-endpoints) |
| Mistral, Groq, DeepSeek, xAI, Together, OpenRouter | each service's own | to check against its docs before we list it |

"OpenAI-compatible" varies by service. DeepSeek, for example, is reported not to
enforce schemas. A profile can therefore set `structured_output: native`
(default) or `prompt` (the schema goes into the prompt). Orcha checks the
answer in both cases. We call a service supported once it has passed the live
check in section 9.

Google Vertex AI and AWS signed requests need tokens that expire, not a fixed
key. They come later (roadmap AI 1b).

**Rules**

- A step chooses a provider and, optionally, one of that provider's `models`.
  URLs and keys never come from a workflow.
- Keys are read from the secret provider for each request, so a rotated key
  works without a restart. A name used here can't be listed in a workflow's
  `secrets`.
- A key with plain `http://` is a configuration error unless the host is
  loopback.
- Redirects are refused: one could send the key and prompt to another host.

**Ollama notes.** From the Docker container the address is
`http://host.docker.internal:11434/v1` (checked on Docker Desktop; on Linux it
needs an `extra_hosts` entry). Context size can't be set per request; it
belongs to the model (`PARAMETER num_ctx` in a Modelfile,
[Ollama](https://docs.ollama.com/api/openai-compatibility)).

**Known limits.** All `ai` steps share one circuit breaker, so a failing provider
can block a healthy one in workflows that turn it on. A cancel or deadline waits
for a DNS lookup that is already running, as the operating system offers no way
to stop one.

## 4. The `ai` step

| Param | Meaning |
|---|---|
| `provider` | Required. A configured provider |
| `prompt` | Required |
| `system` | Optional instructions |
| `model` | Optional; must be in the provider's `models` |
| `output_schema` | Optional JSON Schema for the answer |
| `max_output_tokens` | Default 8000. Includes the model's reasoning |
| `effort` | Optional `low`, `medium` or `high`, sent only when set |

There is no `temperature`: current Claude models reject it.

Output, the same on every provider:

```json
{"success": true, "text": "...", "json": {"action": "restart"},
 "provider": "claude", "model": "claude-opus-5-6",
 "usage": {"input_tokens": 812, "output_tokens": 96}}
```

**When it fails**

| Cause | `retry` repeats it? |
|---|---|
| Rate limit, overload, server or network error | Yes, after two quick retries inside the step that follow `Retry-After` |
| Answer doesn't match `output_schema` | Yes |
| Answer cut off at `max_output_tokens` | No |
| The model refused | No |
| Wrong key, unknown model, invalid request | No |

A cut-off answer is never passed on as a success. In the Ollama test it was an
empty string with HTTP 200, so the stop reason is checked before the text.

**Schema subset.** Providers accept different parts of JSON Schema. Orcha
supports `type`, `properties`, `required`, `additionalProperties: false`,
`items`, `enum`, `const`, `anyOf` and `description`, and rejects anything else
when the workflow is saved. The codebase has no schema validator today; this
subset is small enough to write ourselves.

## 5. The `agent` step

Params are those of `ai`, with `goal` in place of `prompt`, plus:

| Param | Default | Meaning |
|---|---|---|
| `tools` | required | Names of saved jobs, 1 to 32 |
| `max_turns` | 10 | Model requests |
| `token_budget` | 100000 | Input plus output tokens over all turns |

**Tools are saved jobs.** A job already has what a tool needs: a name, a
description, typed inputs, declared outputs, timeouts and history.

- The tool's parameters come from the job's `inputs`. Arguments go through
  `bind_inputs`, so a wrong type is refused. The model sees the error and can
  correct itself.
- The model sees only the job's declared `outputs`, not its step results, cut at
  32 KiB with a note that they were cut.
- Each call is a nested run, as with `run_job`: its own history entry, the
  agent's deadline and cancellation, and the existing cycle and depth checks.
- A failing tool is reported to the model and doesn't fail the agent.
- Calls in one turn run one after another in the first version.
- A listed job must exist, have a description, declare outputs and have no
  `sensitive` input. Otherwise the agent fails before its first request.

**The final answer is a tool too.** With `output_schema`, Orcha adds a
`submit_answer` tool with that schema, checks what the model submits, and
returns any error so it can try again. The obvious alternative, sending tools
and a schema in one request, gave invented answers. Measured on local Ollama,
three runs per model, asking why a service fails when the logs name the database:

| Model | Tools + schema in one request | `submit_answer` |
|---|---|---|
| ornith | never read the logs, said "disk" 3 of 3 | read the logs, "db" 3 of 3 |
| gemma4 | never read the logs, said "network" 3 of 3 | read the logs 3 of 3, but broke the `enum` each time |
| glm-4.7-flash | never read the logs, three different causes | read the logs, "db" 3 of 3 |

The gemma4 result is why Orcha checks the answer itself. Dropping the tools for
a last, schema-only request is not an option either: current Claude models
reject a conversation whose tool list changed. For the same reason the
conversation is append-only, and each provider's reasoning items are sent back
unchanged.

**Output:** the `ai` output plus `turns`, `stop` and `tool_calls: [{job, run_id,
status}]`. Running out of turns or tokens fails the step as `Limit`, which a
`try` can catch. The budget is checked after each reply, so the last one can
exceed it by at most its `max_output_tokens`.

## 6. Security

**What leaves the server.** Prompts, goals and tool results go to the chosen
provider. Before sending, Orcha masks the run's secrets and `sensitive` inputs,
as it does in logs. It can't recognise a password that simply appears in a log
file. For such data, use a local provider.

**Model output is untrusted.** Text in a log or web page can steer a model. The
design assumes this happens: the worst case is that the agent runs **any listed
job with any arguments its inputs accept**. So list jobs you would accept being
run that way.

**Shell injection is the main trap.** Checked on the current build: a job with
`cmd: "echo logs of {{inputs.s}}"` and the value `billing; echo INJECTED` runs
the second command. The same value passed through `env` stays plain text.
Therefore:

- a job can't be an agent tool if a `shell_exec` step puts an input directly into
  `cmd`; the error says to use `env`. This catches the direct case, not every
  indirect one;
- inputs gain an optional `enum`, which limits what a model can ask for.

**Cost.** Besides the per-step limits, `ai.max_tokens_per_run` (default 500000)
caps a whole run, nested runs included.

**Who may use it.** The same callers as any other step. An API token can already
run shell commands and saved jobs, so a special rule would protect nothing.

## 7. Where the code goes

Both steps are **built into the server**, like `run_job`, rather than plugins:
they need the job service and provider keys, and keys shouldn't be handed to
plugins.

| Part | Place |
|---|---|
| Profiles and validation | `config/AiConfig.hpp`, `config/ConfigValidator.hpp` |
| Common request and reply, three adapters | `ai/ModelClient.hpp`, `ai/*Adapter.cpp` |
| Schema subset | `ai/OutputSchema.*` |
| Steps | `ai/AiCommand.hpp`, `ai/AgentCommand.hpp` |
| Transport | `commands/HttpClient.hpp`, unchanged at first |

The first version doesn't stream. The HTTP client gives up after 60 s without
data, and a model can think for longer, so these requests use the step's own
deadline instead (10 minutes if none is set). Cancelling closes the connection.

## 8. Slices

1. **`ai` with `openai_compatible`**: profiles, schema checks, masking. Works
   with Ollama, so it can be tried without an account.
2. **`openai` and `anthropic` adapters.**
3. **`agent`**: jobs as tools, `submit_answer`, budgets, the shell check, input
   `enum`.
4. **Dashboard**: provider picker, and an agent view with each tool call linked
   to its run.

Later: streaming, parallel tool calls, Vertex and AWS signing, approval before
an action. Landlock (`docs/step-isolation.md`, slice 3) should come before
agents get jobs that change things.

## 9. Tests

- **Every build:** a local fake server per adapter checks the exact request and
  plays back replies: success, tool calls, refusal, cut-off, bad JSON, 429 with
  `Retry-After`, a stalled connection, a redirect. No network, no cost.
- **Live check, run by hand:** the example in section 2 against a named
  provider. Ollama is free. Paid providers need your key and your go-ahead.
- **Security:** no key or masked value appears in requests, output, history or
  logs; an unlisted job, a wrong type and the injection case are all refused.

## 10. Decisions (confirmed 2027-01-02)

1. **Agent tools are saved jobs only**, not plain commands.
2. **Three adapters**, with OpenAI on Responses.
3. **Secrets are masked before anything is sent**, to local providers too.

4. **Defaults:** 10 turns, 100000 tokens per agent, 500000 per run.
