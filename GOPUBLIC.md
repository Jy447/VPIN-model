# Go-public checklist for the VPIN repo

I can't authenticate against your GitHub, so the repo-public + pin step
is **your** action.  Below is the minimal list and the commands to run.

## 1. Repo hygiene before flipping public

```bash
cd /home/sun/csapp/VPIN
make -C code clean         # remove build artifacts
git status                 # confirm clean tree
git log --oneline | head   # confirm history is presentable
```

Things to check are NOT in any committed file:

- API keys (Alpaca, Binance, Polygon, etc.)
- Internal paths (`/home/sun`, `C:\Users\sunAr\...`)
- Personal email beyond what's in commit metadata
- Large binary blobs (LOBSTER zips, Binance zips — these should be in
  `.gitignore`)

```bash
grep -rIn "sk-\\|api_key\\|password\\|secret" --include="*.{cpp,hpp,py,sh,md}" . || echo "OK"
```

If `LOBSTER_*.zip` or `BTCUSDT-*.zip` are tracked, untrack them:

```bash
git rm --cached data/LOBSTER_*.zip data/BTCUSDT-*.zip 2>/dev/null
echo 'data/LOBSTER_*.zip' >> .gitignore
echo 'data/BTCUSDT-*.zip' >> .gitignore
git add .gitignore
git commit -m "exclude LOBSTER/Binance raw zips from git"
```

## 2. Top-of-README badges (drop in *before* the first heading)

```markdown
[![C++](https://img.shields.io/badge/C++-20-blue)]()
[![Python](https://img.shields.io/badge/Python-3.8+-green)]()
[![License](https://img.shields.io/badge/license-MIT-blue)]()
[![Build](https://img.shields.io/badge/make%20test--all-passing-green)]()
```

Add a `LICENSE` file (MIT or Apache-2.0).  Without it, the repo is
technically "all rights reserved" by default, which deters
contributors.

## 3. Add a `CONTRIBUTING.md` and `CHANGELOG.md` (optional but pinning-friendly)

GitHub auto-detects these and shows them in the "Insights" pane, which
makes the pin look more substantial.

## 4. The "go public" steps

```bash
# 4a. push current state
git push origin main

# 4b. flip the toggle (web UI):
#     Settings → Danger Zone → Change visibility → Make public

# 4c. or via gh CLI:
gh repo edit Jy447/VPIN-model --visibility public --accept-visibility-change-consequences
```

## 5. Pin the repo on your profile

GitHub web UI:

```
Profile → Customize your pins → check VPIN-model → Save
```

You can pin up to 6 repos.  Order them by what you want recruiters /
collaborators to see first.

## 6. Publish the blog

Three places that work without setup:

| Where | How | URL shape |
|---|---|---|
| GitHub Wiki | `BLOG.md` → wiki page | `github.com/Jy447/VPIN-model/wiki` |
| `gh-pages` branch | `git checkout --orphan gh-pages; cp BLOG.md index.md; ...` | `jy447.github.io/VPIN-model/` |
| Medium / Substack / personal blog | paste `BLOG.md` body | wherever |

The cheapest is GitHub Pages on the same repo:

```bash
git checkout --orphan gh-pages
git rm -rf .
cp ../BLOG.md index.md
echo 'theme: jekyll-theme-cayman' > _config.yml
git add index.md _config.yml
git commit -m "blog post: §0.3 retrospective"
git push origin gh-pages
```

Then GitHub web UI → Settings → Pages → Source: gh-pages.

## 7. Pin the blog post link in the repo

Append to README top-matter:

```markdown
> **Read first:** [Why my AS2008 market maker keeps losing money — a §0.3
> retrospective](https://jy447.github.io/VPIN-model/) — the project's
> elevator pitch in 4 minutes.
```

## 8. Final sanity check

```bash
# clone fresh as if you were a stranger
cd /tmp && git clone https://github.com/Jy447/VPIN-model
cd VPIN-model
make -C code test-all          # should pass
bash data/_dl_papers.sh        # should fetch ~15 PDFs
```

If those two commands succeed on a clean checkout, the repo is shippable.

## What NOT to do

- **Don't rebase or force-push public history.** Once public, the commit
  hashes are durable references in any link to the project.
- **Don't add a "performance numbers" badge that flips green/red on a
  CI workflow.**  Backtest numbers vary with config; an automated
  pass/fail makes the project look like it's claiming a tradable strategy.
  Use static badges.
- **Don't commit the academic LOBSTER zips.**  Their license forbids
  redistribution; the `_dl_lobster.sh` script is the legal substitute.
