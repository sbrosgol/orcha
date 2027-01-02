# Step isolation: keeping shell steps away from the server

Status: **accepted 2027-01-02** (all four recommendations in section 9).
Slice 1 (section 5.1) is built; slices 2-4 are not.
Roadmap: SaaS stage 1, "a step can't read any server credential".

## 1. Summary

A `shell_exec` command runs as the server's own user. It no longer inherits the
server's environment (`3c8fca5`), but it can still read and change the server's
files, signal the server, and use sockets the server left open.

The request was to run steps as a separate user. Prototypes showed that this
helps, but it is the weaker first move: it needs privileges that hardened
containers forbid, and two steps running at once share that user, so they can
read each other's secrets. Linux's **Landlock** sandbox needs no privileges and
separates the steps from each other too.

**Proposal:**

1. Close inherited descriptors and tighten file modes, now, on every platform.
2. Start each command through a small helper, `orcha-step`, which applies
   Landlock. On by default where the kernel supports it.
3. Add the separate user as an optional second layer in the same helper.

## 2. What a step could do before slice 1

Checked on the debug build at `47971cc` with a `shell_exec` step:

| Target | Result |
|---|---|
| Job database (`orcha-jobs.db`) | Read and write. Created `0644`, so **any** user on the host can read it |
| Server secret (`orcha-jobs.db.key`) and admin account file | Read and write (`0600`, but same user) |
| Server process | Can be signalled, so a step can stop it |
| Listening socket and open client connections | **Inherited.** A step could accept requests meant for the server, including ones carrying the admin login |
| Log file | Inherited open for writing |
| Working directory | The server's own |

The inherited sockets matter most: neither a separate user nor Landlock takes
away a descriptor that is already open.

## 3. Goals and limits

**A shell step must not be able to:**
- read or change the server's files, or read its memory or environment;
- signal the server (kernel permitting, section 4) or use its sockets;
- read the files or environment of another run's steps.

**Not covered here:**
- **Plugins.** They are loaded into the server process, so no per-command
  sandbox applies to them. Signing decides which ones are trusted. Moving them
  out of the process is stage 3 (workers).
- **Network access.** A step can still reach internal addresses and the
  server's own port. Network rules are a separate stage 1 item.
- **Hostile tenants.** This reduces the damage a step can do. It does not make
  it safe for customers who distrust each other to share a server; that needs
  sandboxed workers.
- **CPU, memory and disk quotas.**

## 4. Options compared

Prototyped in Ubuntu 24.04 containers, kernel 7.0, Landlock ABI 8.

| | Separate user (launcher with `setuid`/`setgid` capabilities) | Landlock (same user) |
|---|---|---|
| Server key and admin file | Blocked | Blocked |
| Job database | **Readable** until its mode is fixed | Blocked |
| `/proc/1/environ` | Blocked | Blocked |
| Signal the server | Blocked | Blocked; **allowed before ABI 6** (simulated) |
| Another step's `env` secrets and files | **Readable** (same step user) | Blocked |
| Server can cancel the step | **No**: a supervisor must do it | Yes |
| Docker defaults | Works | Works |
| `no-new-privileges` | **Fails** | Works |
| `--cap-drop ALL` | **Fails** unless `SETUID` and `SETGID` are added back | Works |
| Privileged code to maintain | Yes | None |
| Platforms | Linux; macOS if started as root | Linux with Landlock enabled |

Starting the container as root and dropping privileges also works with
`no-new-privileges` if it keeps `SETUID` and `SETGID`, but not where running as
root is forbidden. Unprivileged user namespaces are refused under Docker's
default settings.

Landlock support: Ubuntu enabled it from 22.04 and Red Hat added it in RHEL 9.6,
according to their trackers. Debian and the managed Kubernetes services are
unconfirmed, so the server must detect it at run time. Kernel documentation
dates signal scoping to ABI 6 and TCP connect rules to ABI 4.

`git`, `python3`, `curl` over HTTPS, `mktemp`, pipes and heredocs all worked
under the prototype's rules. `/dev/urandom` and `/tmp` needed rules of their own.

## 5. Design

### 5.1 Everywhere: descriptors and file modes

- `Process::run_shell` passes only descriptors 0-2: `POSIX_SPAWN_CLOEXEC_DEFAULT`
  on macOS, `posix_spawn_file_actions_addclosefrom_np` on Linux (glibc 2.34+;
  the image has 2.39). Standard input becomes `/dev/null`.
- The server creates its database `0600` and its log `0640`, and takes the extra
  permissions off existing ones. Not with `umask 077`: steps would inherit it,
  and every file they create would silently become private.
- `HttpServer` marks its sockets close-on-exec, which also covers plugins that
  start processes their own way.
- `PythonDownloader` and `PowerShellDownloader` called `system()`, which bypasses
  all of this. They use `run_shell` now.

### 5.2 `orcha-step`, the helper

A small separate program with no dependencies, installed beside `orcha`:

```
orcha-step --workspace DIR [--read PATH]... [--write PATH]... -- /bin/sh -c CMD
```

It sets `no_new_privs`, applies the Landlock rules, then `exec`s the command, so
it leaves no extra process and the pid, process group, exit code and
cancellation all work as they do now. A separate program is needed because code
running between `fork` and `exec` in a multi-threaded server is very restricted.

If any part of the setup fails, it reports the reason on a close-on-exec pipe
and the step fails without running the command. Once isolation is on, a step
never falls back to running without it.

### 5.3 What a step may access

| Access | Paths |
|---|---|
| Read and execute | `/usr`, `/bin`, `/sbin`, `/lib*`, `/etc`, `/opt`, `/proc`, `/sys` |
| Devices | `/dev/null`, `/dev/zero`, `/dev/full`, `/dev/random`, `/dev/urandom`, `/dev/tty` |
| Read and write | The run's workspace, `/tmp` |
| From configuration | `steps.read_paths`, `steps.write_paths` |

Landlock can only add access, never carve out an exception. So startup refuses
(exit 2) any configured path that contains a server file: the database, server
secret, admin file, `orcha.yaml`, `secrets.directory`, logs or plugin
directories. The built-in paths are checked the same way.

### 5.4 Run workspace

Each run gets a private directory, created `0700` when first needed under
`steps.workspace_dir` (default: `workspaces` beside the job database).

- It is the command's working directory, `HOME` and `TMPDIR`.
- All steps of a run share it, across retries, rollback and `finally`. A nested
  `run_job` gets its own.
- It is removed when the run ends. Leftovers are removed at server start, under
  the same rule that marks another process's runs `interrupted`.
- It is not durable. Stage 2 must decide what a resumed run finds there.

### 5.5 Passing it to plugins

`IStepHost` gains two appended methods (`version()` 2, no ABI bump):

- `process_prefix()`: the `orcha-step` arguments to put before a command, or
  empty. `run_shell` uses it through `control.host()`.
- `workspace()`: the run's directory, for plugins that write files. The
  downloaders use it instead of the server's working directory.

An uploaded plugin built with older headers ignores both, so the processes it
starts are not isolated until it is rebuilt.

### 5.6 Optional second layer: a separate user

`steps.user: orcha-step` adds a user switch before Landlock. Because the server
cannot signal another user's process, `orcha-step` then stays as a supervisor:

- The supervisor keeps the server's user, so the server can signal it and the
  step cannot. It holds `CAP_SETUID`, `CAP_SETGID` and `CAP_KILL` as file
  capabilities; only the server's group may run it.
- It accepts only the user named in a root-owned file, never one from its
  arguments. Otherwise anyone who can run it could become any user.
- On `SIGTERM`, or when the server dies, it stops the command's process group,
  then kills it after the grace period.
- It hands the workspace to the step user and cleans it up, since the server
  cannot delete that user's files.

It adds protection on kernels before ABI 6 and a second barrier if Landlock has
a flaw. It is not available with `no-new-privileges`.

## 6. Configuration

| Key | Default | Meaning |
|---|---|---|
| `steps.isolation` | `auto` | `auto`: on if the kernel supports it, else a warning. `required`: refuse to start without it. `off` |
| `steps.read_paths`, `steps.write_paths` | none | Extra paths for steps |
| `steps.workspace_dir` | beside the job database | Where run workspaces go |
| `steps.user` | none | The second layer (section 5.6) |

The level in force is decided once at startup, logged, and shown in the
dashboard and the admin API: for example "isolated", "isolated, except
signals" or "not isolated". The command-line runner uses the same settings.

macOS and Windows have no Landlock: `auto` warns there and `required` refuses to
start. macOS still gets section 5.1; Windows gets only the file changes that
apply to it.

## 7. What breaks for existing workflows

| Workflow relies on | After | Fix |
|---|---|---|
| Files relative to the server's directory | The command starts in the workspace | Absolute path plus `steps.read_paths` or `write_paths` |
| Files left for a **later run** | Removed with the workspace | A directory in `steps.write_paths` |
| `~/.ssh`, `~/.aws`, `~/.kube` | `HOME` is the workspace | Secrets through `env`, or `read_paths` plus the tool's own variable (`KUBECONFIG`) |
| Python or PowerShell downloaded into the server's directory | Downloaded into the workspace, once per run | Install it in the image |
| `sudo` or other setuid programs | Refused by `no_new_privs` | `steps.isolation: off`, or a remote call |

## 8. Delivery and tests

Each slice ships on its own:

1. **Descriptors, modes, downloaders** (5.1). Small, changes no workflow, and
   closes the socket hole. Should not wait for the rest.
2. **Workspace** (5.4, 5.5).
3. **`orcha-step` with Landlock** (5.2, 5.3, 6).
4. **Separate user** (5.6), only if wanted.

Tests that must fail without the change:
- a step lists its descriptors and finds only 0-2;
- a step cannot read, write or signal each target in section 2;
- two steps at once cannot read each other's `env` or files;
- timeout and cancel still stop the whole process group;
- a failed setup fails the step and the command never runs;
- a configured path containing a server file exits 2;
- leftovers are removed after a crash, but not another live server's.

The Linux tests need a Linux CI job, which does not exist yet: today's suites
run on macOS, where Landlock tests would be skipped. That job comes first in
slice 3, and also runs the tests under `no-new-privileges` and `--cap-drop ALL`.

Reviews: `architecture-reviewer` and `concurrency-reviewer` for slices 2-4,
`orchestration-reviewer` for the workspace lifetime.

## 9. Decisions (all accepted 2027-01-02)

| # | Question | Recommendation |
|---|---|---|
| 1 | Landlock first, with the separate user optional? | **Yes.** It protects more, and works in hardened containers |
| 2 | On by default (`auto`)? | **Yes**, with an upgrade note. It breaks the workflows in section 7, but off by default leaves most servers exposed |
| 3 | Private workspace as working directory and `HOME`? | **Yes.** Otherwise steps need access to the server's directory |
| 4 | Shared `/tmp` writable? | **Yes** for now. Many scripts assume it. The cost: files there are visible to other runs |

## 10. Sources

- Prototypes and probes run on 2027-01-01 (sections 2 and 4).
- [Landlock kernel documentation](https://docs.kernel.org/userspace-api/landlock.html)
- [Docker's default seccomp profile](https://docs.docker.com/engine/security/seccomp/)
- [Ubuntu: enable Landlock by default](https://lists.ubuntu.com/archives/kernel-team/2021-December/126339.html)
- [Red Hat: RHEL-8810](https://issues.redhat.com/browse/RHEL-8810)
