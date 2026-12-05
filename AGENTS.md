# Fork Workflow & Agent Guide (`ykrivopalov/openbounty`)

This file lives **only on `dev`** (fork-specific documentation). Never include `AGENTS.md` or `.github/workflows/deploy-pages.yml` in pull requests to upstream (`dannyheskett/openbounty`).

## 1. Repository & Branch Topology

- **`origin`**: `https://github.com/ykrivopalov/openbounty.git` (personal fork, GitHub **default branch: `dev`**)
- **`upstream`**: `https://github.com/dannyheskett/openbounty.git` (mainstream repo, fetch-only)
- **`main`**: Clean 1-to-1 mirror of `upstream/main`.
  - **Never commit fork changes directly to `main`.**
  - Keep `main` synced with `upstream/main` (via GitHub "Sync fork" or `git fetch upstream && git checkout main && git merge --ff-only upstream/main && git push origin main`).
- **`dev`**: **GitHub default branch** and active development & testing branch for this fork.
  - Because `dev` is the default branch, every fresh checkout/session starts on `dev` and loads `AGENTS.md` automatically.
  - Push changes directly to `origin dev` without waiting for PR review (owner reviews only when preparing upstream PRs).
  - Pushing to `dev` automatically builds and deploys the King's Bounty WebAssembly build to **https://ykrivopalov.github.io/openbounty/** via `.github/workflows/deploy-pages.yml`.
- **`pr/<feature-name>`**: Short-lived branches created off clean `upstream/staging` when porting a specific feature or bugfix to upstream. Deleted after upstream merges the PR.

## 2. Commit Discipline on `dev`

Features on `dev` will be ported to upstream selectively and **in arbitrary order**. To keep cherry-picking and extraction painless:

- **One feature or fix per commit** (or a small, cohesive sequence of commits for one feature).
- **Never mix categories in a single commit:**
  1. **Fork-only infrastructure** (`AGENTS.md`, `.github/workflows/deploy-pages.yml`) — stays on `dev` only, never sent upstream.
  2. **Independent bugfixes** (e.g., castle/menu navigation, touch hitboxes) — easiest to upstream first.
  3. **Standalone features** (e.g., autosave slot, mobile handheld touch deck) — each upstreamed as its own focused PR.
- **Do not modify upstream workflows** (`.github/workflows/{build,release,ci,asc-setup,attribution-guard,promotion}.yml`) or affect upstream release artifacts.
- **Keep commit metadata clean:** upstream's `.github/workflows/attribution-guard.yml` rejects commits whose author/committer/message matches its banned pattern.

## 3. Common Workflows

### Everyday Development (Fast Iteration)
1. Work on `dev`.
2. Verify locally:
   - `make -j"$(nproc)"` (checks native build + `libtest-pass`, `ios-purity`, `touch-guard`, `page-guard`)
   - `make test` (all unit/e2e/regression tests must pass)
   - `source third_party/emsdk/emsdk_env.sh && make web-kings-bounty` (for web/mobile changes)
3. Commit cleanly and push directly to `origin dev`.
4. GitHub Actions (`.github/workflows/deploy-pages.yml`) automatically updates `https://ykrivopalov.github.io/openbounty/`.

### Syncing Upstream Changes into `dev`
```bash
git fetch upstream   # fetches both upstream/main and upstream/staging
git checkout main
git merge --ff-only upstream/main
git push origin main

git checkout dev
git merge main
git push origin dev
```
Prefer `git merge main` into `dev` (avoids force-pushing `dev` and re-resolving old conflicts).

### Porting a Single Feature to Upstream (in Any Order)
1. Fetch the latest upstream branches (`git fetch upstream`, making sure both `upstream/main` and `upstream/staging` are up to date; sync `main` as well).
2. For new features (or behavior changes), open/discuss an Issue on `dannyheskett/openbounty` first to get alignment before writing/submitting code.
3. Branch off `upstream/staging` (**not `main`**): `git checkout -b pr/<feature-name> upstream/staging` — `.github/workflows/promotion.yml` rejects any PR targeting `main` other than upstream's own `staging -> main` release PRs.
4. Bring over only that feature (`git cherry-pick <sha>` for atomic commits, or extract the relevant subset of changes). Exclude fork-only files (`AGENTS.md`, `.github/workflows/deploy-pages.yml`).
5. Follow `CONTRIBUTING.md` requirements:
   - Match file idioms and keep `-Wall -Wextra` clean.
   - Keep `engine/` pure (must never include raylib or headers from `src/`, `demo/`, `autoplay/`).
   - Respect `test_legacy_freeze` (protects legacy King's Bounty screens) and keep `CL_IS_MODERN` visual-only (never alter gameplay rules).
   - Add or update unit/e2e tests for any behavior change.
   - Any documentation updates must describe current state only in English present-perfect tense (no dates, wishlists, or words like "now"/"new"/"used to").
6. Run full checks (`make`, `make test`, web build if applicable); note that upstream CI validates every PR on Linux, Windows, macOS, Web, Android, and iOS.
7. Present the clean diff to the user for review before opening a PR from `ykrivopalov:pr/<feature-name>` into **`dannyheskett:staging`** (title must end with `(#<issue>)`; upstream squash-merges PRs).
8. After upstream merges into `staging` (and later promotes `staging -> main`), sync `main` (or merge `upstream/staging`), merge into `dev`, and delete `pr/<feature-name>`.

## 4. Technical Invariants to Remember

- **Strict C99 (`-std=c99 -Wall -Wextra`):** Under Emscripten, `EM_ASM` / `EM_ASM_INT` fail to compile in `-std=c99` mode. Always use `EM_JS(...)` or `emscripten_run_script(...)` instead.
- **iOS Purity (`ios-purity.stamp`):** Keep `<emscripten.h>` and `EM_JS` behind `#if defined(__EMSCRIPTEN__)` (prefer `src/frame_host.c`), and keep `ios/host_ios.c` in sync if adding functions to `src/frame_host.h`.
- **Touch & Page Guards (`touch-guard.stamp`, `page-guard.stamp`):** Raw `touch_region*` calls belong only in `src/uitouch.c` and `src/touch.c`.
- **Web Scope:** This fork's GitHub Pages deployment builds and deploys **only `kings-bounty`** (not `glory-of-rome`) at the site root.
