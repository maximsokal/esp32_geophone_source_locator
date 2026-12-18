---
name: lintobot
description: MANDATORY after you edit or create any source file in this repository, and before you report a task as done, commit, or hand work to another agent. Runs the Lintobot AI linter (Gemini Decision 2 via a local adapter) on the files you changed and tells you what to review. Also use when asked to run lintobot, read its report, or add or change a rule in lintobot.yml. Skipping it is a process failure.
---

# lintobot

Lintobot checks the plain-language rules in `lintobot.yml` against a file with a decision model (Gemini Decision 2 through a local adapter) and returns only a probability that each rule is broken. The file content is sent to Google.

It is a signal, not a verdict. It never replaces the project's tests, builds or real-hardware checks.

## When to run (required)

1. After you finish editing: run it on every source file you changed or created (steps below).
2. Again after you fix findings, on the files you touched.
3. Before you write the final report or commit.

Do not run it for docs-only, formatting-only or config-only changes that match no pattern in `lintobot.yml`: it skips unmatched files by itself.

## Run

Run from the repository root in PowerShell. Always pass explicit file paths.

```powershell
$f = @(git diff --name-only HEAD; git ls-files -o --exclude-standard) | Where-Object { $_ -match '\.(c|h|py|ts|tsx|js|mjs|rs|md)$' -and (Test-Path -LiteralPath $_) } | Sort-Object -Unique
if ($f) { lintobot @f --no-shell --format pretty } else { 'no changed source files' }
```

- Never run bare `lintobot`, `lintobot .` or `lintobot --diff` here: the walk over the whole tree crashes (`EPERM scandir` or `Maximum call stack size exceeded`). Explicit file paths work.
- `--dry-run` shows the exact questions and sends nothing. Add `--no-cache` to force a fresh answer.
- Needs the Gemini adapter running (it starts at Windows logon; check with `Get-NetTCPConnection -LocalPort 11436 -State Listen`, start with `& $HOME\.lintobot\start-gemini-adapter.ps1`) and these user variables, already set: `LINTOBOT_MODEL=typesafe/gemini-decision-2`, `LINTOBOT_BASE_URL=http://127.0.0.1:11436/v1/systemone`, `LINTOBOT_API_KEY=local-adapter`. A shell started before they were set does not have them: set them for the process or open a new shell. Code is sent to Google (free tier). Do not run it on files with secrets, personal data or user data from `state/`, `books/`, `dubs/`.
- Local fallback with no network: `. $HOME\.lintobot\use-ollama.ps1` (model `d1` in Ollama; noisier, many false positives).
- A large file is checked in parts and takes up to a minute.

## Exit codes

| Code | Meaning | Action |
| --- | --- | --- |
| 0 | No errors (warnings may exist) | Review the warnings, then continue |
| 1 | At least one rule looks broken | Review each finding |
| 2 | Bad config, bad usage or no model set | Fix the setup; report `BLOCKED` with the exact error |
| 3 | Model unreachable or checks skipped | Start the adapter and retry; if it still fails, report `BLOCKED` |

A run that exited 2 or 3 is not a pass. Never write "lintobot passed" for it.

## Read the report

- `❌` error, `⚠️` warning, `✅` holds. The percent is the confidence that the rule is broken. `lines 120–300` is the part of a large file that failed.
- For every `❌` and `⚠️`: open those lines, judge them against the rule sentence, then either fix the code or dismiss the finding with a one-line reason.
- The model is small and not calibrated. Expect false positives. Never change code only to silence a finding, and never edit `lintobot.yml` rules or thresholds to make a finding disappear.
- If a rule fires on most files, it is too vague. Tell the owner and propose a sharper wording with `ask` and `criteria`; do not loosen it yourself.

## Report

Add one line to the final report: `lintobot | files checked | exit code | errors, warnings | each finding fixed or dismissed with reason`. If it was not run, say `NOT RUN` and why.

## Edit rules

Rules live in `lintobot.yml`: a sentence that must hold, under the `pattern` of the files it covers. Say one thing per rule and name what to look for. Options: `error`, `warning` (thresholds, or `false`), `ask`, `criteria` (`yes:`/`no:`), `hint`, `except`, `whole: true`. Check a new rule with `--dry-run`, then on one known good and one known bad file before keeping it.
