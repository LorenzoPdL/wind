# AGENTS.md

Repository guidance for AI agents and human contributors working on `wind` (`wind_overlay`, Windows C++20).

## 1. Code & Documentation Philosophy

- **Code is the documentation.** Write modules, types, functions, and control flow so the big picture is obvious from reading the code itself.
- **No filler docs.** Do not create extra markdown docs, architecture overviews, changelogs, or comments that explain *what* code does.
- **Document only unclear decisions—and when to break them.** Besides `AGENTS.md` and the public `README.md`, the only allowed documentation is explaining non-obvious decisions:
  - Why a specific constraint, Win32/DirectX quirk, ordering requirement, or structural tradeoff exists.
  - What assumption or invariant forced it, so future agents know **what to question and when it is safe to break or replace that decision** for a cleaner design.
  - Prefer a short `why` comment directly at the decision site (e.g., runtime symbol resolution or resource shutdown order). Use `docs/decisions/<topic>.md` only if a decision spans multiple subsystems and cannot live clearly at one code site.

## 2. Git & Automatic Versioning

Even when the user does not explicitly ask for git operations, version your work cleanly:

- **Never commit directly to `main` / `master`.** Enforced by `.git/hooks/pre-commit` (`scripts/pre-commit-guard.sh`). Always branch from the default branch:
  - `feat/<short-name>`
  - `fix/<short-name>`
  - `refactor/<short-name>`
  - `chore/<short-name>`
  - `docs/<short-name>`
- **Parallel agents use worktrees.** If another agent or human may be editing concurrently, use an isolated `git worktree` (and its own gitignored `build/` directory) rather than sharing a working tree. Remove the worktree (`git worktree remove` + `git worktree prune`) and its `build/` directory as soon as its work is integrated or handed back so temporary checkouts and builds do not accumulate on disk.
- **Commit verified checkpoints automatically.** When you finish a coherent unit of work and checks pass, commit it on your branch without waiting to be asked. Keep unrelated changes (e.g., refactor vs. bug fix) in separate commits.
- **Respect dirty working trees.** Run `git status` before staging and stage only the files for your task (`git add <paths>`). Never sweep unrelated changes into your commit.
- **Commit format:** Concise Conventional Commits:
  - `<type>(<scope>): <imperative summary>` (e.g., `fix(stroke): clamp eraser hit radius`, `refactor(ui): unify panel backdrop setup`).
  - Add a short body only when the *why* or broken assumption isn't obvious from the diff.
- **Landing changes:** Push finished, tested topic branches to `origin` (GitHub) rather than leaving work local-only. Never open/merge a PR or merge into `main`/`master` without explicit user confirmation (or explicit upfront instruction)—when in doubt, ask first. Never force-push the default branch, rewrite shared history, or pass `--no-verify`.
- **Clean up merged branches immediately:** Merged topic branches should never linger locally or on `origin`—they clutter the repo overview and tie up worktrees and build directories. Whenever a branch is merged (locally or via PR), remove any associated worktree, safe-delete the local branch (`git branch -d <branch>`; never `-D` unless explicitly discarding unmerged work), delete the remote branch (`git push origin --delete <branch>` or `gh pr merge --delete-branch`), and prune stale refs (`git fetch --prune`). Always confirm a branch's commits are merged before deleting it.
- **Pre-commit guard:** `.git/hooks/pre-commit` rejects direct commits to `main`/`master`, secrets, machine-local user paths, private LAN IPs, and non-placeholder emails. On a fresh clone, install it with:
  ```sh
  cp scripts/pre-commit-guard.sh .git/hooks/pre-commit && chmod +x .git/hooks/pre-commit
  ```

## 3. Build & Verification Before Committing

Do not commit broken builds or failing tests on any branch:

- Build with CMake (`CMakeLists.txt`, Ninja + MSVC in `build/`):
  - `cmake --build build`
- Run the test executables before committing code changes:
  - `build\wind_smoke_test.exe`
  - `build\wind_fuzz_test.exe`
  - (Or `ctest --test-dir build --output-on-failure` when CMake/CTest is on `PATH`.)
- **Build & disk hygiene:** Keep `build/` untracked (already ignored in `.gitignore`) and avoid accumulating multiple `build-*`/`out/` directories across branches or runs. Clean up worktree `build/` folders, pulled dependency caches, and retired build directories as soon as their branch is merged or parked—stopping any running `wind_overlay.exe` or test binary first so Windows file locks do not block deletion.
