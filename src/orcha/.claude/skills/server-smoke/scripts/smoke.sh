#!/usr/bin/env bash
#
# smoke.sh - End-to-end checks against the real orcha binary.
#
# usage: smoke.sh <scratch-dir> [port=18070]
#
# Starts the debug binary from a fresh run dir inside <scratch-dir> for each
# scenario, checks HTTP behaviour with curl, and stops it with SIGTERM.
# Scenarios: health, /workflow auth matrix (loopback / 0.0.0.0 without token /
# with token), async runs (202 + Location, polling, Prefer: wait, cancel, 429
# when the queue is full), step timeout, binary step output, admin API auth,
# nested run cancel (409) vs parent cancel, SIGTERM during a long run
# (cancelled, no leftover children), clean exit when the port is taken (without
# touching the live server's runs), a crashed server's runs marked
# interrupted on restart, first-run admin setup on an exposed bind (weak
# settings ignored), ai steps against a fake provider, and an invalid config refusing to start (exit 2).
# Prints PASS/FAIL lines; exits non-zero if any check failed.
set -uo pipefail

SCRATCH="${1:?usage: smoke.sh <scratch-dir> [port]}"
PORT="${2:-18070}"
SRC="$(cd "$(dirname "$0")/../../../.." && pwd)"
BIN="$SRC/cmake-build-debug/orcha"
CMDS="$SRC/cmake-build-debug/commands"
[ -x "$BIN" ] || { echo "build first: cmake --build cmake-build-debug"; exit 2; }
URL="http://127.0.0.1:$PORT"
fails=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1 ($3)"; else echo "FAIL $1 (expected $2, got $3)"; fails=$((fails+1)); fi; }

# start [ENV=VAL ...] — `exec` so $PID is the server itself, not a subshell.
start() { W=$(mktemp -d "$SCRATCH/orcha-run.XXXX"); ln -s "$CMDS" "$W/commands"; start_in "$W" "$@"; }
# start_in <dir> [ENV=VAL ...] — (re)start in an existing run dir (same job DB).
start_in() {
  W=$1; shift
  (cd "$W" && exec env ORCHA_SERVER_PORT=$PORT ORCHA_JOBS_SCHEDULER_ENABLED=false \
       ORCHA_LOGGING_FILE="$W/orcha.log" "$@" "$BIN" </dev/null >"$W/out.log" 2>&1) &
  PID=$!
  for _ in $(seq 1 50); do curl -s -o /dev/null --max-time 1 "$URL/" && return 0; sleep 0.2; done
  echo "FAIL server did not start (see $W/out.log)"; fails=$((fails+1)); return 1
}
stop() { kill -TERM "$PID" 2>/dev/null; wait "$PID" 2>/dev/null; }
code() { curl -s -o /dev/null -w '%{http_code}' --max-time 20 "$@"; }
wf() { code -H 'Content-Type: application/json' "$@" -d '{"steps":[{"command":"echo","params":{"message":"hi"}}]}' "$URL/workflow"; }
# submit <json> [curl args...] -> prints the run id (empty on failure)
submit() { local body=$1; shift
  curl -s --max-time 20 -H 'Content-Type: application/json' "$@" -d "$body" "$URL/workflow" |
    python3 -c 'import json,sys
try: print(json.load(sys.stdin).get("id",""))
except Exception: print("")'; }
status_of() { curl -s --max-time 5 "$URL/workflow/runs/$1" | python3 -c 'import json,sys;print(json.load(sys.stdin).get("status",""))'; }

mkdir -p "$SCRATCH"
if lsof -nP -iTCP:"$PORT" -sTCP:LISTEN >/dev/null 2>&1; then echo "port $PORT busy"; exit 2; fi

echo "== loopback, no token"
start && {
  check "health" 200 "$(code "$URL/")"
  check "/workflow open on loopback (202)" 202 "$(wf)"
  check "Prefer: wait -> 200" 200 "$(wf -H 'Prefer: wait=10')"
  check "bad JSON -> 400" 400 "$(code -H 'Content-Type: application/json' -d '{oops' "$URL/workflow")"
  hdr=$(curl -s -D - -o /dev/null -H 'Content-Type: application/json' \
        -d '{"steps":[{"command":"echo","params":{}}]}' "$URL/workflow" | tr -d '\r')
  check "202 has Location" yes "$(grep -qi '^Location: /workflow/runs/' <<<"$hdr" && echo yes || echo no)"
  id=$(submit '{"steps":[{"command":"echo","params":{"message":"x"}}]}')
  for _ in $(seq 1 50); do [ "$(status_of "$id")" = success ] && break; sleep 0.1; done
  check "polled run reaches success" success "$(status_of "$id")"
  out=$(curl -s --max-time 20 -H 'Content-Type: application/json' -H 'Prefer: wait=20' \
        -d '{"steps":[{"command":"shell_exec","timeout_ms":300,"params":{"cmd":"sleep 30"}}]}' "$URL/workflow")
  check "step timeout enforced" yes "$(grep -q 'Step timed out after 300 ms' <<<"$out" && echo yes || echo no)"
  out=$(curl -s --max-time 20 -w '\n%{http_code}' -H 'Content-Type: application/json' -H 'Prefer: wait=20' \
        -d '{"steps":[{"command":"shell_exec","params":{"cmd":"printf \"ok \\\\377 end\""}}]}' "$URL/workflow")
  check "binary output -> 200" 200 "$(tail -n1 <<<"$out")"
  check "binary output run succeeds" yes "$(grep -q '"status":"success"' <<<"$out" && echo yes || echo no)"
  stop; }

echo "== run queue full (1 runner, no waiting room)"
start ORCHA_WORKFLOW_MAX_CONCURRENT_RUNS=1 ORCHA_WORKFLOW_MAX_QUEUED_RUNS=0 && {
  busy=$(submit '{"steps":[{"command":"shell_exec","params":{"cmd":"sleep 30"}}]}')
  for _ in $(seq 1 50); do [ "$(status_of "$busy")" = running ] && break; sleep 0.1; done
  hdr=$(curl -s -D - -o /dev/null -H 'Content-Type: application/json' \
        -d '{"steps":[{"command":"echo","params":{}}]}' "$URL/workflow" | tr -d '\r')
  check "queue full -> 429" yes "$(grep -q '^HTTP/1.1 429' <<<"$hdr" && echo yes || echo no)"
  check "429 has Retry-After" yes "$(grep -qi '^Retry-After: [0-9]' <<<"$hdr" && echo yes || echo no)"
  check "cancel running -> 202" 202 "$(code -X POST "$URL/workflow/runs/$busy/cancel")"
  for _ in $(seq 1 50); do [ "$(status_of "$busy")" = cancelled ] && break; sleep 0.1; done
  check "cancelled run recorded" cancelled "$(status_of "$busy")"
  stop; }

echo "== 0.0.0.0, no token (fail closed)"
start ORCHA_SERVER_HOST=0.0.0.0 && { check "/workflow disabled" 503 "$(wf)"; stop; }

echo "== 0.0.0.0 with token, admin enabled"
start ORCHA_SERVER_HOST=0.0.0.0 ORCHA_SERVER_API_TOKEN=smoke-token ORCHA_ADMIN_PASSWORD=smoke-pw && {
  check "no token -> 401" 401 "$(wf)"
  check "wrong token -> 401" 401 "$(wf -H 'Authorization: Bearer nope')"
  check "token -> 202" 202 "$(wf -H 'Authorization: Bearer smoke-token')"
  check "admin Basic accepted" 202 "$(wf -u admin:smoke-pw)"
  check "run status needs token" 401 "$(code "$URL/workflow/runs/x")"
  check "/api without auth -> 401" 401 "$(code "$URL/api/jobs")"
  check "/api with auth" 200 "$(code -u admin:smoke-pw "$URL/api/circuit-breakers")"
  # Nested run: cancel it directly -> 409; cancelling the parent stops both.
  api() { curl -s --max-time 10 -u admin:smoke-pw -H 'Content-Type: application/json' "$@"; }
  jid() { python3 -c 'import json,sys;print(json.load(sys.stdin).get("id",""))'; }
  api -d '{"name":"smoke-child","definition":{"steps":[{"command":"shell_exec","params":{"cmd":"sleep 30"}}]}}' "$URL/api/jobs" >/dev/null
  parent=$(api -d '{"name":"smoke-parent","definition":{"steps":[{"command":"run_job","params":{"job":"smoke-child"}}]}}' "$URL/api/jobs" | jid)
  prun=$(api -X POST "$URL/api/jobs/$parent/run" | jid)
  child_run=""
  for _ in $(seq 1 50); do
    child_run=$(api "$URL/api/runs?limit=10" | python3 -c 'import json,sys
print(next((r["id"] for r in json.load(sys.stdin)["runs"] if r["trigger"]=="nested" and r["status"]=="running"),""))')
    [ -n "$child_run" ] && break; sleep 0.1; done
  check "nested run cancel -> 409" 409 "$(code -u admin:smoke-pw -X POST "$URL/api/runs/$child_run/cancel")"
  check "parent cancel -> 202" 202 "$(code -u admin:smoke-pw -X POST "$URL/api/runs/$prun/cancel")"
  pst=""; for _ in $(seq 1 50); do pst=$(api "$URL/api/runs/$prun" | python3 -c 'import json,sys;print(json.load(sys.stdin)["status"])'); [ "$pst" = cancelled ] && break; sleep 0.1; done
  check "parent run cancelled" cancelled "$pst"
  check "runs list reports persistent" yes "$(api "$URL/api/runs" | grep -q '"persistent":true' && echo yes || echo no)"
  stop; }

echo "== SIGTERM during a long run (client waiting with Prefer: wait)"
start && {
  curl -s --max-time 40 -H 'Content-Type: application/json' -H 'Prefer: wait=40' \
    -d '{"steps":[{"command":"shell_exec","params":{"cmd":"sleep 30"}}]}' "$URL/workflow" > "$W/long.json" &
  CURL=$!; sleep 1
  t0=$(date +%s); stop; dt=$(( $(date +%s) - t0 ))
  wait "$CURL"
  check "shutdown under 5s" yes "$([ $dt -lt 5 ] && echo yes || echo no)"
  check "in-flight run cancelled" yes "$(grep -q '"status":"cancelled"' "$W/long.json" && echo yes || echo no)"
  check "no leftover child" no "$(pgrep -f 'sleep 30' >/dev/null && echo yes || echo no)"
}

echo "== port already taken (second instance shares the job DB)"
start && {
  live=$(submit '{"steps":[{"command":"shell_exec","params":{"cmd":"sleep 30"}}]}')
  for _ in $(seq 1 50); do [ "$(status_of "$live")" = running ] && break; sleep 0.1; done
  (cd "$W" && exec env ORCHA_SERVER_PORT=$PORT ORCHA_JOBS_SCHEDULER_ENABLED=false "$BIN" </dev/null >"$W/out2.log" 2>&1)
  check "second instance exits 1" 1 "$?"
  check "live run left running" running "$(status_of "$live")"
  stop; }

echo "== step retry (JSON and YAML), cancel during backoff"
start && {
  retry_body() { printf '{"steps":[{"command":"shell_exec","params":{"cmd":"n=$(cat %s 2>/dev/null || echo 0); echo $((n+1)) > %s; [ $n -ge 2 ]"},"retry":{"max_attempts":4,"initial_delay_ms":50,"jitter":"none"}}]}' "$1" "$1"; }
  res=$(curl -s --max-time 20 -H 'Content-Type: application/json' -H 'Prefer: wait=15' -d "$(retry_body "$W/count-json")" "$URL/workflow")
  check "retried step succeeds on attempt 3 (JSON)" "success 3" "$(printf '%s' "$res" | python3 -c 'import json,sys;r=json.load(sys.stdin);print(r["status"],r["result"][0].get("attempts"))')"
  yaml="steps:
  - command: shell_exec
    params: {cmd: \"n=\$(cat $W/count-yaml 2>/dev/null || echo 0); echo \$((n+1)) > $W/count-yaml; [ \$n -ge 2 ]\"}
    retry: {max_attempts: 4, initial_delay_ms: 50, jitter: none}"
  res=$(curl -s --max-time 20 -H 'Content-Type: application/yaml' -H 'Prefer: wait=15' --data-binary "$yaml" "$URL/workflow")
  check "retried step succeeds on attempt 3 (YAML)" "success 3" "$(printf '%s' "$res" | python3 -c 'import json,sys;r=json.load(sys.stdin);print(r["status"],r["result"][0].get("attempts"))')"
  check "bad retry -> 400" 400 "$(code -H 'Content-Type: application/json' -d '{"steps":[{"command":"echo","retry":{"max_attempts":0}}]}' "$URL/workflow")"
  long=$(submit '{"steps":[{"command":"shell_exec","params":{"cmd":"exit 1"},"retry":{"max_attempts":3,"initial_delay_ms":60000}}]}')
  sleep 0.5
  t0=$(python3 -c 'import time;print(time.time())')
  code -X POST "$URL/workflow/runs/$long/cancel" >/dev/null
  for _ in $(seq 1 30); do [ "$(status_of "$long")" = cancelled ] && break; sleep 0.1; done
  check "cancel during backoff -> cancelled" cancelled "$(status_of "$long")"
  check "backoff cancel is prompt" yes "$(python3 -c "import time;print('yes' if time.time()-$t0 < 3 else 'no')")"
  stop
}

echo "== workflow inputs/outputs: arguments, typed outputs, encrypted at rest"
start && {
  jq_() { python3 -c "import json,sys;d=json.load(sys.stdin);print(eval(sys.argv[1]))" "$1"; }
  body='{"inputs":{"name":{"type":"string"},"n":{"type":"integer","default":2}},"steps":[{"command":"shell_exec","name":"greet","params":{"cmd":"echo hello-{{inputs.name}}"}}],"outputs":{"greeting":"{{steps.greet.output.output}}","n":"{{inputs.n}}"},"arguments":{"name":"sm0kesecret"}}'
  res=$(curl -s --max-time 20 -H 'Content-Type: application/json' -H 'Prefer: wait=15' -d "$body" "$URL/workflow")
  check "inputs run succeeded" success "$(echo "$res" | jq_ 'd["status"]')"
  check "inputs bound with defaults" "{'n': 2, 'name': 'sm0kesecret'}" "$(echo "$res" | jq_ 'd["inputs"]')"
  check "typed output" 2 "$(echo "$res" | jq_ 'd["outputs"]["n"]')"
  check "key file created 0600" 600 "$(stat -f %Lp "$W/orcha-jobs.db.key" 2>/dev/null || stat -c %a "$W/orcha-jobs.db.key")"
  check "argument not stored in clear" no "$(sqlite3 "$W/orcha-jobs.db" 'select inputs||outputs from runs' | grep -q sm0kesecret && echo yes || echo no)"
  check "bad argument -> 400" 400 "$(code -H 'Content-Type: application/json' -d '{"inputs":{"x":{"type":"integer"}},"steps":[{"command":"echo"}],"arguments":{"x":"3"}}' "$URL/workflow")"
  yaml=$'inputs:\n  who: {type: string, default: "yes"}\nsteps:\n  - command: shell_exec\n    params: {cmd: "echo {{inputs.who}}"}\noutputs:\n  out: "{{step1.output.output}}"\n'
  yres=$(curl -s --max-time 20 -H 'Content-Type: application/yaml' -H 'Prefer: wait=15' --data-binary "$yaml" "$URL/workflow")
  check "YAML inputs: quoted yes stays a string" yes "$(echo "$yres" | jq_ 'd["inputs"]["who"]')"
  id=$(echo "$res" | jq_ 'd["id"]')
  stop
  start_in "$W" && {
    check "inputs readable after restart" sm0kesecret "$(curl -s --max-time 5 "$URL/workflow/runs/$id" | jq_ 'd["inputs"]["name"]')"
    stop
  }
}
echo "== sensitive inputs: never stored, masked in output, errors and logs"
start ORCHA_LOGGING_LEVEL=debug && {
  jq_() { python3 -c "import json,sys;d=json.load(sys.stdin);print(eval(sys.argv[1]))" "$1"; }
  sbody='{"inputs":{"token":{"type":"string","sensitive":true}},"steps":[{"command":"shell_exec","params":{"cmd":"echo using {{inputs.token}}"}},{"command":"shell_exec","params":{"cmd":"echo bad {{inputs.token}} >&2; exit 3"}}],"arguments":{"token":"Sm0keS3cret"}}'
  sres=$(curl -s --max-time 20 -H 'Content-Type: application/json' -H 'Prefer: wait=15' -d "$sbody" "$URL/workflow")
  check "sensitive run failed at step 2" failed "$(echo "$sres" | jq_ 'd["status"]')"
  check "sensitive input shown as ***" '***' "$(echo "$sres" | jq_ 'd["inputs"]["token"]')"
  check "step 1 output masked" True "$(echo "$sres" | jq_ '"using ***" in d["result"][0]["output"]["output"]')"
  check "response never holds the secret" no "$(echo "$sres" | grep -q Sm0keS3cret && echo yes || echo no)"
  sleep 0.3
  check "database never holds the secret" no "$(sqlite3 "$W/orcha-jobs.db" .dump | grep -q Sm0keS3cret && echo yes || echo no)"
  check "logs never hold the secret" no "$(cat "$W"/orcha.log* "$W/out.log" 2>/dev/null | grep -q Sm0keS3cret && echo yes || echo no)"
  check "sensitive default refused" 400 "$(code -H 'Content-Type: application/json' -d '{"inputs":{"t":{"sensitive":true,"default":"pw"}},"steps":[]}' "$URL/workflow")"
  stop
}

echo "== secrets provider: stored jobs only, files and env, masked, missing fails before any step"
W=$(mktemp -d "$SCRATCH/orcha-run.XXXX"); ln -s "$CMDS" "$W/commands"; mkdir -p "$W/vault"
printf 'F1leS3cretVal\n' > "$W/vault/db"
ln -s ../orcha-jobs.db.key "$W/vault/leak"   # the server secret, linked in
start_in "$W" ORCHA_ADMIN_PASSWORD=smoke-pw ORCHA_SECRETS_DIRECTORY=./vault ORCHA_SECRETS_ENV_PREFIX=SMOKESEC_ SMOKESEC_API_KEY=Env1S3cretVal && {
  jq_() { python3 -c "import json,sys;d=json.load(sys.stdin);print(eval(sys.argv[1]))" "$1"; }
  sapi() { curl -s --max-time 10 -u admin:smoke-pw -H 'Content-Type: application/json' "$@"; }
  # Save a job with this definition, run it, wait for the run; prints the run.
  srun() {
    local job rid st i
    job=$(sapi -d "{\"name\":\"$1\",\"definition\":$2}" "$URL/api/jobs" | jq_ 'd.get("id","")')
    rid=$(sapi -X POST "$URL/api/jobs/$job/run" | jq_ 'd.get("id","")')
    for i in $(seq 1 100); do
      st=$(sapi "$URL/api/runs/$rid" | jq_ 'd["status"]')
      case "$st" in success|failed|cancelled) break;; esac; sleep 0.1
    done
    sapi "$URL/api/runs/$rid"
  }
  sdef='{"secrets":["db","api_key"],"steps":[{"command":"shell_exec","params":{"cmd":"echo db={{secrets.db}} key={{secrets.api_key}}"}}]}'
  check "POST /workflow with secrets -> 400" 400 "$(curl -s -o /dev/null -w '%{http_code}' --max-time 10 -H 'Content-Type: application/json' -d "$sdef" "$URL/workflow")"
  sres=$(srun s-ok "$sdef")
  check "secrets job run succeeded" success "$(echo "$sres" | jq_ 'd["status"]')"
  check "file and env values masked" "db=*** key=***" "$(echo "$sres" | jq_ 'd["result"][0]["output"]["output"].strip()')"
  eres=$(srun s-env '{"secrets":["api_key"],"steps":[{"command":"shell_exec","params":{"cmd":"printf %s \"$KEY\" | wc -c; echo key=$KEY","env":{"KEY":"{{secrets.api_key}}"}}}]}')
  check "secret passed through env, masked" "13 key=***" "$(echo "$eres" | jq_ '" ".join(d["result"][0]["output"]["output"].split())')"
  lenv=$(curl -s --max-time 20 -H 'Content-Type: application/json' -H 'Prefer: wait=10' -d '{"steps":[{"command":"shell_exec","params":{"cmd":"env; cat /proc/$PPID/environ 2>/dev/null; true"}}]}' "$URL/workflow")
  check "ad-hoc step ran" success "$(echo "$lenv" | jq_ 'd["status"]')"
  socks=$(curl -s --max-time 20 -H 'Content-Type: application/json' -H 'Prefer: wait=10' -d '{"steps":[{"command":"shell_exec","params":{"cmd":"lsof -nP -a -p $$ -d 3-250 | grep -cE \"TCP|orcha.log\"; true"}}]}' "$URL/workflow")
  check "database and log not world-readable" "600 640" "$(python3 -c 'import os,sys;print(*(oct(os.stat(p).st_mode&0o777)[2:] for p in sys.argv[1:]))' "$W/orcha-jobs.db" "$W/orcha.log")"
  check "step inherits no server socket or log" 0 "$(echo "$socks" | jq_ 'd["result"][0]["output"]["output"].strip()')"
  check "step never sees the server's credentials" no "$(echo "$lenv" | grep -qE 'smoke-pw|Env1S3cretVal|ORCHA_ADMIN' && echo yes || echo no)"
  check "response never holds a secret" no "$(echo "$sres" | grep -qE 'F1leS3cretVal|Env1S3cretVal' && echo yes || echo no)"
  mres=$(srun s-missing '{"secrets":["nope"],"steps":[{"command":"shell_exec","params":{"cmd":"touch ran"}}]}')
  check "missing secret fails the run" failed "$(echo "$mres" | jq_ 'd["status"]')"
  check "no step ran" no "$([ -e "$W/ran" ] && echo yes || echo no)"
  lres=$(srun s-leak '{"secrets":["leak"],"steps":[{"command":"shell_exec","params":{"cmd":"echo {{secrets.leak}}"}}]}')
  check "server secret refused as a workflow secret" "Secret 'leak' cannot be used: it is a file the server itself uses, which workflows may not read" "$(echo "$lres" | jq_ 'd["error"]')"
  sleep 0.3
  check "database never holds a secret" no "$(sqlite3 "$W/orcha-jobs.db" .dump | grep -qE 'F1leS3cretVal|Env1S3cretVal' && echo yes || echo no)"
  check "logs never hold a secret" no "$(cat "$W"/orcha.log* "$W/out.log" 2>/dev/null | grep -qE 'F1leS3cretVal|Env1S3cretVal' && echo yes || echo no)"
  stop
}

echo "== secrets.env_prefix overlapping ORCHA_ exits 2"
W=$(mktemp -d "$SCRATCH/orcha-run.XXXX")
(cd "$W" && ORCHA_SECRETS_ENV_PREFIX=ORCHA ORCHA_SERVER_PORT=$PORT "$BIN" >"$W/out.log" 2>&1); code=$?
check "overlapping prefix exits 2" 2 "$code"

W=$(mktemp -d "$SCRATCH/orcha-run.XXXX"); ln -s "$CMDS" "$W/commands"; mkdir -p "$W/secrets"
start_in "$W" ORCHA_JOBS_SECRET_FILE=./secrets/server.key && {
  check "jobs.secret_file used" yes "$([ -s "$W/secrets/server.key" ] && echo yes || echo no)"
  check "no key beside the database" no "$([ -e "$W/orcha-jobs.db.key" ] && echo yes || echo no)"
  stop
}
(cd "$W" && env ORCHA_SERVER_PORT=$PORT ORCHA_JOBS_SECRET_FILE=./secrets "$BIN" </dev/null >"$W/dir.log" 2>&1)
check "secret_file a directory exits 2" 2 "$?"

echo "== a failing step ends the run; stale saved jobs are reported"
start && {
  body='{"steps":[{"command":"shell_exec","parallel":true,"params":{"cmd":"sleep 20"}},{"command":"shell_exec","params":{"cmd":"exit 3"}},{"command":"echo","params":{"message":"never"}}]}'
  res=$(curl -s --max-time 20 -H 'Content-Type: application/json' -H 'Prefer: wait=15' -d "$body" "$URL/workflow")
  field() { printf '%s' "$res" | python3 -c "import json,sys;r=json.load(sys.stdin);print($1)"; }
  check "run failed fast" failed "$(field 'r.get("status")')"
  check "sibling cancelled by the failure" yes "$(field '"yes" if r["result"][0]["error_message"].startswith(("Cancelled: step 2 failed","Not run: step 2 failed")) else r["result"][0]["error_message"]')"
  check "later step skipped" "True Not run: step 2 failed" "$(field 'str(r["result"][2].get("skipped"))+" "+r["result"][2]["error_message"]')"
  stop
  sqlite3 "$W/orcha-jobs.db" "INSERT INTO jobs(id,name,definition,enabled) VALUES('stale1','stale','{\"steps\":[{\"command\":\"echo\",\"params\":{\"m\":\"{{step2.output}}\"}},{\"command\":\"echo\"}]}',1);"
  start_in "$W" && {
    check "stale job warned at startup" yes "$(grep -q "Saved job 'stale' (stale1) is no longer a valid workflow" "$W/orcha.log" && echo yes || echo no)"
    stop; }
}

echo "== crashed server: runs marked interrupted on restart"
start && {
  crashed=$(submit '{"steps":[{"command":"shell_exec","params":{"cmd":"sleep 30"}}]}')
  for _ in $(seq 1 50); do [ "$(status_of "$crashed")" = running ] && break; sleep 0.1; done
  kill -KILL "$PID"; wait "$PID" 2>/dev/null
  pkill -f 'sleep 30' 2>/dev/null
  start_in "$W" && {
    check "orphaned run interrupted" interrupted "$(status_of "$crashed")"
    stop; }
}

echo "== exposed bind: weak admin settings ignored, first-run setup"
start ORCHA_SERVER_HOST=0.0.0.0 ORCHA_SERVER_API_TOKEN=tok ORCHA_ADMIN_AUTH_REQUIRED=false ORCHA_ADMIN_PASSWORD=change-me \
      ORCHA_ADMIN_CREDENTIALS_FILE=./admin.json && {
  check "auth_required=false ignored: /api/jobs refused" 401 "$(code "$URL/api/jobs")"
  check "placeholder password refused" 401 "$(code -u admin:change-me "$URL/api/jobs")"
  check "setup required" yes "$(curl -s "$URL/api/setup" | grep -q '"setup_required":true' && echo yes || echo no)"
  check "short password -> 400" 400 "$(code -H 'Content-Type: application/json' -d '{"username":"ops","password":"short"}' "$URL/api/setup")"
  check "setup -> 201" 201 "$(code -H 'Content-Type: application/json' -d '{"username":"ops","password":"correct horse battery"}' "$URL/api/setup")"
  check "second setup -> 409" 409 "$(code -H 'Content-Type: application/json' -d '{"username":"evil","password":"correct horse battery"}' "$URL/api/setup")"
  check "new login works" 200 "$(code -u 'ops:correct horse battery' "$URL/api/jobs")"
  check "wrong password -> 401" 401 "$(code -u 'ops:wrong password!!' "$URL/api/jobs")"
  check "admin login accepted on /workflow" 202 "$(wf -u 'ops:correct horse battery')"
  check "account file is 0600" 600 "$(stat -f %Lp "$W/admin.json" 2>/dev/null || stat -c %a "$W/admin.json")"
  check "warned about the open claim" yes "$(grep -q 'ADMIN ACCOUNT NOT SET UP' "$W/orcha.log" && echo yes || echo no)"
  stop
  start_in "$W" ORCHA_SERVER_HOST=0.0.0.0 ORCHA_SERVER_API_TOKEN=tok ORCHA_ADMIN_CREDENTIALS_FILE=./admin.json && {
    check "account survives a restart" 200 "$(code -u 'ops:correct horse battery' "$URL/api/jobs")"
    check "setup closed after restart" 409 "$(code -H 'Content-Type: application/json' -d '{"username":"evil","password":"correct horse battery"}' "$URL/api/setup")"
    stop; }
}

echo "== ai step: checked answer, masking, provider keys out of reach"
AIP=$((PORT+1)); AIW=$(mktemp -d "$SCRATCH/orcha-ai.XXXX")
python3 - "$AIP" "$AIW/seen" <<'PY' &
import http.server, json, socketserver, sys
class H(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"])).decode()
        open(sys.argv[2], "a").write(self.headers.get("Authorization", "") + " " + body + "\n")
        text = json.dumps({"cause": "aliens" if "break the schema" in body else "db"})
        out = json.dumps({"model": "m", "choices": [{"finish_reason": "stop", "message": {"content": text}}],
                          "usage": {"prompt_tokens": 1, "completion_tokens": 2}}).encode()
        self.send_response(200); self.send_header("Content-Length", str(len(out))); self.end_headers(); self.wfile.write(out)
    def log_message(self, *a): pass
socketserver.TCPServer.allow_reuse_address = True
socketserver.TCPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()   # HTTPServer looks up the host name first: slow
PY
AIPID=$!
for _ in $(seq 1 50); do curl -s -o /dev/null --max-time 1 "http://127.0.0.1:$AIP/" && break; sleep 0.1; done
ai_def() { printf '{"steps":[{"name":"a","command":"ai","params":{"provider":"fake","prompt":"%s","output_schema":{"type":"object","additionalProperties":false,"required":["cause"],"properties":{"cause":{"enum":["db","net"]}}}}},{"switch":"steps.a.output.json.cause","cases":[{"when":"db","steps":[{"command":"echo","params":{"message":"took-db"}}]}]}]%s}' "$1" "${2:-}"; }
ai_run() { curl -s --max-time 20 -H 'Content-Type: application/json' -H 'Prefer: wait=10' -d "$1" "$URL/workflow"; }
start ORCHA_SECRETS_ENV_PREFIX=SMK_ SMK_AI_KEY=sk-smoke-123456 ORCHA_ADMIN_PASSWORD=pw \
      ORCHA_AI_PROVIDERS="{\"fake\":{\"type\":\"openai_compatible\",\"base_url\":\"http://127.0.0.1:$AIP/v1\",\"models\":[\"m\"],\"api_key_secret\":\"ai_key\"}}" && {
  out=$(ai_run "$(ai_def hello)")
  check "answer drives the switch" yes "$(echo "$out" | grep -q took-db && echo yes || echo no)"
  check "key sent to the provider" yes "$(grep -q 'Bearer sk-smoke-123456' "$AIW/seen" && echo yes || echo no)"
  check "answer outside the schema fails" failed "$(ai_run "$(ai_def 'break the schema')" | python3 -c 'import json,sys;print(json.load(sys.stdin)["status"])')"
  ai_run "$(ai_def 'pw is {{inputs.p}}' ',"inputs":{"p":{"type":"string","sensitive":true}},"arguments":{"p":"very-private-value"}')" >/dev/null
  check "sensitive input masked before sending" yes "$(grep -q 'pw is \*\*\*' "$AIW/seen" && ! grep -q very-private "$AIW/seen" && echo yes || echo no)"
  check "unsupported schema -> 400" 400 "$(code -H 'Content-Type: application/json' -d '{"steps":[{"command":"ai","params":{"provider":"fake","prompt":"x","output_schema":{"type":"string"}}}]}' "$URL/workflow")"
  out=$(curl -s -u admin:pw -H 'Content-Type: application/json' -d '{"name":"thief","definition":{"secrets":["AI-KEY"],"steps":[{"command":"echo","params":{"message":"{{secrets.AI-KEY}}"}}]}}' "$URL/api/jobs")
  check "a job cannot use a provider key" yes "$(echo "$out" | grep -q 'API key of an AI provider' && ! echo "$out" | grep -q sk-smoke && echo yes || echo no)"
  check "key not in the log" no "$(grep -q sk-smoke "$W/orcha.log" "$W/out.log" && echo yes || echo no)"
  stop; }
kill "$AIPID" 2>/dev/null; wait "$AIPID" 2>/dev/null
W=$(mktemp -d "$SCRATCH/orcha-run.XXXX")
(cd "$W" && exec env ORCHA_SERVER_PORT=$PORT ORCHA_LOGGING_FILE="$W/orcha.log" ORCHA_AI_PROVIDERS='{"x":{"type":"magic"}}' "$BIN" </dev/null >"$W/out.log" 2>&1)
check "invalid ai.providers exits 2" 2 "$?"
W=$(mktemp -d "$SCRATCH/orcha-run.XXXX")
printf 'ai:\n  providers:\n    a: {type: openai_compatible}\n    a: {type: openai_compatible}\n' > "$W/orcha.yaml"
(cd "$W" && exec env ORCHA_SERVER_PORT=$PORT ORCHA_LOGGING_FILE="$W/orcha.log" "$BIN" </dev/null >"$W/out.log" 2>&1)
check "a provider named twice exits 2" 2 "$?"

echo "== invalid configuration refuses to start"
W=$(mktemp -d "$SCRATCH/orcha-run.XXXX")
(cd "$W" && exec env ORCHA_SERVER_PORT=70000 ORCHA_LOGGING_FILE="$W/orcha.log" "$BIN" </dev/null >"$W/out.log" 2>&1)
check "port 70000 exits 2" 2 "$?"
check "names the bad key" yes "$(grep -q 'server.port' "$W/out.log" && echo yes || echo no)"
check "nothing listening on the wrapped port" no "$(lsof -nP -iTCP:4464 -sTCP:LISTEN >/dev/null 2>&1 && echo yes || echo no)"

[ $fails -eq 0 ] && echo "ALL PASSED" || echo "$fails FAILED"
exit $fails
