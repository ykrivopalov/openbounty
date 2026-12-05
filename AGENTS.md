# Fork Workflow & Agent Guide (`ykrivopalov/openbounty`)

This file lives **only on `dev`** (fork-specific documentation). Never include `AGENTS.md` or `.github/workflows/deploy-pages.yml` in pull requests to upstream (`dannyheskett/openbounty`).

## 1. Repository & Branch Topology

- **`origin`**: `https://github.com/ykrivopalov/openbounty.git` (personal fork)
- **`upstream`**: `https://github.com/dannyheskett/openbounty.git` (mainstream repo, fetch-only)
- **`main`**: Clean 1-to-1 mirror of `upstream/main`.
  - **Never commit fork changes directly to `main`.**
  - Keep `main` synced with `upstream/main` (via GitHub "Sync fork" or `git fetch upstream && git checkout main && git merge --ff-only upstream/main && git push origin main`).
- **`dev`**: Active development & testing branch for this fork.
  - Push changes directly to `origin dev` without waiting for PR review (owner reviews only when preparing upstream PRs).
  - Pushing to `dev` automatically builds and deploys the King's Bounty WebAssembly build to **https://ykrivopalov.github.io/openbounty/** via `.github/workflows/deploy-pages.yml`.
- **`pr/<feature-name>`**: Short-lived branches created off clean `main` (`upstream/main`) when porting a specific feature or bugfix to upstream. Deleted after upstream merges the PR.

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
git fetch upstream
git checkout main
git merge --ff-only upstream/main
git push origin main

git checkout dev
git merge main
git push origin dev
```
Prefer `git merge main` into `dev` (avoids force-pushing `dev` and re-resolving old conflicts).

### Porting a Single Feature to Upstream (in Any Order)
1. Sync `main` with `upstream/main`.
2. Branch off `main`: `git checkout -b pr/<feature-name> main`.
3. Bring over only that feature (`git cherry-pick <sha>` for atomic commits, or extract the relevant subset of changes). Exclude fork-only files (`AGENTS.md`, `.github/workflows/deploy-pages.yml`).
4. Run full checks (`make`, `make test`, web build if applicable) and match upstream coding conventions.
5. Present the clean diff to the user for review before opening a PR from `ykrivopalov:pr/<feature-name>` to `dannyheskett:main`.
6. After upstream merges the PR, sync `main`, merge `main` into `dev`, and delete `pr/<feature-name>`.

## 4. Technical Invariants to Remember

- **Strict C99 (`-std=c99 -Wall -Wextra`):** Under Emscripten, `EM_ASM` / `EM_ASM_INT` fail to compile in `-std=c99` mode. Always use `EM_JS(...)` or `emscripten_run_script(...)` instead.
- **iOS Purity (`ios-purity.stamp`):** Keep `<emscripten.h>` and `EM_JS` behind `#if defined(__EMSCRIPTEN__)` (prefer `src/frame_host.c`), and keep `ios/host_ios.c` in sync if adding functions to `src/frame_host.h`.
- **Touch & Page Guards (`touch-guard.stamp`, `page-guard.stamp`):** Raw `touch_region*` calls belong only in `src/uitouch.c` and `src/touch.c`.
- **Web Scope:** This fork's GitHub Pages deployment builds and deploys **only `kings-bounty`** (not `glory-of-rome`) at the site root.
