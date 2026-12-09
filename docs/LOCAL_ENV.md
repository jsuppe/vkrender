# Local environment and committed placeholders

Evidence, harnesses and archived run scripts need this machine's paths, the
Windows test host and its user. Those values live in `local.env` at the
checkout root, which is gitignored, and a git filter keeps them out of commits:

| `local.env` key | placeholder in commits | example |
|---|---|---|
| `FL_LINUX_HOME` | `<linux-home>` | `/home/you` |
| `FL_LINUX_HOST` | `<linux-host>` | `linux-box` |
| `FL_WIN_HOME`   | `<win-home>`   | `C:\Users\you`, matched in `\`, `\\` and `/` spellings |
| `FL_WIN_USER`   | `<win-user>`   | `you`, as in `ssh you@windows-box` |
| `FL_WIN_HOST`   | `<win-host>`   | `windows-box` |

The keys are the ones framelink uses, so a single `local.env` serves both
checkouts side by side.

Set up once per clone (the filter config is shared by its worktrees):

```
python3 tools/setup_local_env.py      # creates local.env from local.env.example
$EDITOR local.env                     # this machine's values
python3 tools/setup_local_env.py --check
```

On commit (`clean`), local values become placeholders; on checkout (`smudge`),
placeholders become this machine's values, so archived scripts such as
`docs/m5/*/run-case.ps1` run unchanged. The filtered paths are `docs/**`,
`test/**`, `tools/**`, `scripts/**`, `examples/**` and every `*.md`.

UTF-16 text is filtered too. PowerShell redirection writes logs as UTF-16 with
a byte-order mark, which is full of NUL bytes; treating that as binary would
pass through exactly the evidence that carries Windows home paths, so the
filter and the checker decode it, rewrite it and re-encode it in place.

Without `local.env` the filter passes content through, so
`python3 tools/check_local_identity.py` runs in CI and fails on any
`/home/<name>` or `C:\Users\<name>` path. It checks staged content, so run it
before committing; with `local.env` present it also checks the exact user and
host names.

Never commit a whole-machine snapshot (process lists, environment dumps,
registry caches); keep those beside the evidence outside the repository.

Commits made before this filter existed still carry the real values in
history; the policy applies from here on, and the checker guards the tip.
