# Patches to other projects

This directory holds weaselway's patches to the compositors (mutter, KWin,
Hyprland, aquamarine and cosmic-comp) and to Mesa, and the script that keeps
them applying to new upstream versions. It is for anyone who changes a patch
or fixes one that no longer applies.

The Mesa patches fix Zink (OpenGL on Vulkan) and Venus (Vulkan through
wulkan) for `weaselway.wulkan.enable`.
Only `nix/overlay.nix` uses them. The changes to the d3d12 and dzn drivers are
in the fork [weaselway/mesa](https://github.com/weaselway/mesa) instead.

## Layout

Each project has a directory with a `project.json` and one directory per
patch series. A series is a list of `git format-patch` files that apply to
one upstream base:

- `main` applies to the upstream main branch at the commit in `project.json`.
  It leads: new patches start here.
- A release series, such as `kwin/6.8`, applies to the newest release tag of
  its range (6.8.0 up to, not including, 6.9). Consumers use it for every
  version in the range.

`project.json` lists the upstream repository, the tag format, the series with
their bases and version ranges, and the patches by subject. A patch can carry
`since` and `until` (the versions it applies to), `why` (the reason for the
range) and `upstream` (the upstream commit that contains the same change).
`skips` keeps a patch off one series, with a reason. Change these fields only
through the script, so the series directories stay in step with them.

`index.json` lists, for each project, the series with their version ranges
and patch files. The script writes it after every change. `distro/install.py`
and `nix/overlay.nix` read it: each picks the series that covers the
package's version, then drops the patches whose `since` or `until` exclude
that exact version. If no series covers the version, both stop with an
error.

## The script

`weaselway-patches.py` needs Python 3 and git. It keeps full
clones of the upstream repositories and its worktrees (git checkouts that
share one clone) in `~/.cache/weaselway-patches`; set
`WEASELWAY_PATCHES_CACHE` to move them, and `WEASELWAY_PATCHES_OFFLINE=1` to
skip fetching. `python3 patches/weaselway-patches.py status` shows every
series and the patches it lacks. `--help` lists all commands.

A command that hits a conflict stops with exit status 2 and prints the
worktree and the next steps. Only one command can be stopped at a time:
finish it with `continue`, or drop it with `abort`.

## Daily update

`.github/workflows/update-patches.yml` runs `update` every day. `update`
checks each project for new release tags, for upstream main moving on, and
for releases that already contain one of the patches. It then ports the
series:

- A new release in a covered range moves the series onto the new tag.
- A release that no series covers gets a new series, made from the closest
  newer series (or `main`).
- A patch that comes out empty on a release, because upstream has the
  change, gets `until` set to that release.

If everything applies, the workflow commits the result to the branch
`patches/update`, opens or updates one pull request into `dev`, and starts
the distro install and image builds on that branch. Merge the pull request
when they pass.

If a patch does not apply, the workflow opens an issue titled
`patches: <project> <ref> does not apply`, with the label `patch-conflict`
and the `git am` output. It updates the issue on later runs and closes it
once the patches apply again.

## Resolving a conflict

Run the command from the issue on your machine, for example:

```sh
python3 patches/weaselway-patches.py port kwin v6.9.0
```

It stops at the patch that conflicts and names the worktree. Fix the files
there, then:

```sh
cd ~/.cache/weaselway-patches/work/kwin/6.9
git add <files>
python3 /path/to/weaselway/patches/weaselway-patches.py continue
```

The script writes the series, copies the remaining patches to it, and
updates `index.json`. Build the result, then commit `patches/`.

If the patch is not needed on that series (upstream fixed the problem in
another way, for example), skip it instead:

```sh
python3 patches/weaselway-patches.py skip kwin 6.9 '<subject>' --why 'upstream does X since 6.9'
```

If the patch is not needed from some version on, set its range for all
series with `bound kwin '<subject>' --until 6.9 --why '...'`.

## Adding or changing a patch

1. Run `checkout <project> main`. It prints the path of a worktree with the
   series applied as commits.
2. Commit the new patch there with plain git, or amend the commit of an
   existing one. Keep the commit in a form upstream would take.
3. Run `export <project> main` to write the commits back as the series.
4. Run `sync <project>` to copy a new patch to every release series it
   applies to. sync matches patches by subject, so it copies only patches a
   series lacks: repeat steps 1 to 3 for each series that needs a changed
   patch.
5. Build and test the series weaselway uses (see `index.json`), then commit
   `patches/`.

`import <project> <source>` adds a patch from a file, an upstream commit or
a pull or merge request URL, with `--series`, `--since`, `--until` and
`--why`.

## Old series

The script never deletes a series. When no supported distro or nixpkgs
release ships a version any more, delete its series with
`remove <project> <series>`.

## Tests

```sh
python3 patches/weaselway-patches-test.py
```

The tests run the script against a throwaway upstream repository. CI runs
them in the lint job of `distro-install.yml`.
