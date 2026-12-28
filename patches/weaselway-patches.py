#!/usr/bin/env python3
"""Keeps weaselway's patches to other projects as patch series, one per upstream version.

Each project (a directory next to this script) has a project.json and one
directory of `git format-patch` files per series. The series `main` sits on
upstream's main branch and leads; each release series sits on the newest
release tag of its version range. Patches are matched by subject. index.json
lists the files for install.py and nix/overlay.nix. See README.md.

Fixing or adding a patch:
  weaselway-patches.py checkout <project> <series>   worktree with the series
  (commit in the worktree with plain git)
  weaselway-patches.py export <project> <series>     writes the files back
  weaselway-patches.py sync <project>                 copies it to every series

  import <project> <file|sha|url> adds a patch from a file, an upstream
  commit or a pull/merge request URL.

How sync works:
  For main first, then each release series from new to old, every patch the
  series lacks is taken from the closest newer series that has it, or else
  from the closest older one. A patch goes only to the series its since/until
  range overlaps, and never to a series it is skipped on. main takes only
  patches without `until`.

Keeping up with upstream:
  check reports release tags the series do not apply to without fuzz, tags
  no series covers, upstream main moving away from main, and releases that
  contain a patch's upstream commit. port rebases a series onto a tag (or
  HEAD for main); a patch that comes out empty gets `until` set to that
  version. update does check and port for CI and writes a report.

When a patch does not apply:
  The command stops with exit status 2 and names the worktree. Resolve the
  conflict there, `git add` the files, and run `continue`. If the patch does
  not belong on that series, run `skip <project> <series> '<subject>' --why`.

Series are never deleted automatically; use `remove`.

Exit status: 0 done, 1 error, 2 stopped for a human (follow the printed steps).
"""

from __future__ import annotations

import argparse
import email
import email.policy
import itertools
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import urllib.request
from collections.abc import Sequence
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any, Final, NoReturn

ROOT: Final = Path(os.environ.get("WEASELWAY_PATCHES_ROOT") or Path(__file__).resolve().parent)
INDEX: Final = "index.json"
MAIN: Final = "main"
CMD: Final = "python3 patches/weaselway-patches.py"
# The script's own commits: unsigned, with a fixed committer. Patch files
# carry only the author, so the committer never shows.
GIT_ENV: Final = {"GIT_COMMITTER_NAME": "weaselway-patches", "GIT_COMMITTER_EMAIL": "weaselway-patches@localhost"}
GIT_CONFIG: Final = ["-c", "commit.gpgsign=false", "-c", "core.autocrlf=false"]

Version = tuple[int, ...]


class PatchError(Exception):
    """An error with hints. Exit status 1."""

    def __init__(self, message: str, hints: Sequence[str] = ()) -> None:
        super().__init__(message)
        self.hints = list(hints)


class Stopped(PatchError):
    """A patch does not apply and needs a human. Exit status 2."""

    def __init__(self, message: str, hints: Sequence[str], details: dict[str, Any]) -> None:
        super().__init__(message, hints)
        self.details = details


def die(message: str, hints: Sequence[str] = ()) -> NoReturn:
    raise PatchError(message, hints)


def parse_version(text: str) -> Version:
    """
    >>> parse_version("6.8"), parse_version("0.57.2")
    ((6, 8), (0, 57, 2))
    """
    match = re.match(r"\d+(\.\d+)*", text)
    if not match:
        die(f"cannot parse the version {text!r}")
    return tuple(int(part) for part in match.group().split("."))


def version_text(version: Version) -> str:
    return ".".join(str(part) for part in version)


def cache_dir() -> Path:
    if path := os.environ.get("WEASELWAY_PATCHES_CACHE"):
        return Path(path)
    return Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "weaselway-patches"


# --- git ---------------------------------------------------------------------


def git(
    args: Sequence[str], cwd: Path, *, check: bool = True, env: dict[str, str] | None = None
) -> subprocess.CompletedProcess[str]:
    r = subprocess.run(
        ["git", *GIT_CONFIG, *args],
        cwd=cwd,
        text=True,
        capture_output=True,
        env={**os.environ, **GIT_ENV, **(env or {})},
        check=False,
    )
    if check and r.returncode != 0:
        die(f"`git {shlex.join(args)}` failed in {cwd}:\n{(r.stderr or r.stdout).strip()}")
    return r


def out(args: Sequence[str], cwd: Path) -> str:
    return git(args, cwd).stdout.strip()


def subject_of(patch: Path) -> str:
    """The subject of a format-patch file, without the [PATCH] prefix."""
    with patch.open("rb") as f:
        message = email.message_from_binary_file(f, policy=email.policy.default)
    subject = str(message.get("Subject", ""))
    subject = re.sub(r"^\[PATCH[^\]]*\]\s*", "", " ".join(subject.split()))
    if not subject:
        die(f"{patch} has no subject")
    return subject


# --- the data ----------------------------------------------------------------


@dataclass
class Series:
    name: str
    base: str
    since: str | None = None
    until: str | None = None

    @property
    def is_main(self) -> bool:
        return self.name == MAIN

    def contains(self, version: Version) -> bool:
        if self.is_main:
            return False
        if self.since is not None and version < parse_version(self.since):
            return False
        return self.until is None or version < parse_version(self.until)


@dataclass
class Patch:
    subject: str
    why: str | None = None
    since: str | None = None
    until: str | None = None
    upstream: str | None = None

    def contains(self, version: Version) -> bool:
        if self.since is not None and version < parse_version(self.since):
            return False
        return self.until is None or version < parse_version(self.until)

    def wants(self, series: Series) -> bool:
        """Whether the patch's range overlaps the series' range."""
        if series.is_main:
            return self.until is None
        if (
            self.until is not None
            and series.since is not None
            and parse_version(self.until) <= parse_version(series.since)
        ):
            return False
        return not (
            self.since is not None
            and series.until is not None
            and parse_version(self.since) >= parse_version(series.until)
        )


@dataclass
class Skip:
    series: str
    subject: str
    why: str


@dataclass
class Project:
    name: str
    upstream: str
    branch: str
    tag: str
    unit: int
    series: list[Series]
    patches: list[Patch] = field(default_factory=list)
    skips: list[Skip] = field(default_factory=list)
    # Release-looking tags that are pre-releases, like KDE's 6.7.90 beta of 6.8.
    exclude: str | None = None

    @property
    def dir(self) -> Path:
        return ROOT / self.name

    @classmethod
    def load(cls, name: str) -> Project:
        path = ROOT / name / "project.json"
        if not path.exists():
            die(f"no project {name}", [f"projects: {', '.join(project_names())}"])
        data = json.loads(path.read_text())
        project = cls(
            name=name,
            upstream=data["upstream"],
            branch=data["branch"],
            tag=data["tag"],
            unit=data["unit"],
            series=[Series(**s) for s in data["series"]],
            patches=[Patch(**p) for p in data.get("patches", [])],
            skips=[Skip(**s) for s in data.get("skips", [])],
            exclude=data.get("exclude"),
        )
        project.validate()
        return project

    def save(self) -> None:
        def clean(item: Any) -> dict[str, Any]:
            return {k: v for k, v in asdict(item).items() if v is not None}

        data = {
            "upstream": self.upstream,
            "branch": self.branch,
            "tag": self.tag,
            **({"exclude": self.exclude} if self.exclude else {}),
            "unit": self.unit,
            "series": [clean(s) for s in self.ordered()],
            "patches": [clean(p) for p in self.patches],
            "skips": [clean(s) for s in self.skips],
        }
        self.dir.mkdir(parents=True, exist_ok=True)
        (self.dir / "project.json").write_text(json.dumps(data, indent=2) + "\n")

    def validate(self) -> None:
        names = [s.name for s in self.series]
        if len(set(names)) != len(names):
            die(f"{self.name}: two series have the same name")
        releases = self.releases()
        for s in releases:
            if s.since is None or s.until is None or parse_version(s.since) >= parse_version(s.until):
                die(f"{self.name} {s.name}: a release series needs since < until")
        for a, b in itertools.pairwise(releases):
            if parse_version(b.since or "") < parse_version(a.until or ""):
                die(f"{self.name}: series {a.name} and {b.name} overlap")

    def releases(self) -> list[Series]:
        """The release series, oldest first."""
        return sorted((s for s in self.series if not s.is_main), key=lambda s: parse_version(s.since or "0"))

    def ordered(self) -> list[Series]:
        """main, then the release series from new to old: the order sync works in."""
        return [s for s in self.series if s.is_main] + self.releases()[::-1]

    def find_series(self, name: str) -> Series:
        for s in self.series:
            if s.name == name:
                return s
        die(f"{self.name} has no series {name}", [f"series: {', '.join(s.name for s in self.ordered())}"])

    def patch(self, subject: str) -> Patch | None:
        return next((p for p in self.patches if p.subject == subject), None)

    def skipped(self, series: str, subject: str) -> bool:
        return any(s.series == series and s.subject == subject for s in self.skips)

    def wanted(self, series: Series) -> list[str]:
        return [p.subject for p in self.patches if p.wants(series) and not self.skipped(series.name, p.subject)]

    def files(self, series: Series | str) -> list[Path]:
        name = series if isinstance(series, str) else series.name
        return sorted((self.dir / name).glob("*.patch"))

    def subjects(self, series: Series | str) -> list[str]:
        return [subject_of(f) for f in self.files(series)]

    def files_for(self, series: Series, version: Version) -> list[Path]:
        """The series' files a build of this version applies."""
        result = []
        for f in self.files(series):
            p = self.patch(subject_of(f))
            if p is None or p.contains(version):
                result.append(f)
        return result

    def covering(self, version: Version) -> Series | None:
        return next((s for s in self.releases() if s.contains(version)), None)

    def unit_of(self, version: Version) -> str:
        return version_text(version[: self.unit])

    def next_unit(self, version: Version) -> str:
        unit = list(version[: self.unit]) + [0] * (self.unit - len(version))
        unit[-1] += 1
        return version_text(tuple(unit))

    def tag_re(self) -> re.Pattern[str]:
        return re.compile(re.escape(self.tag).replace(re.escape("{version}"), r"(\d+(?:\.\d+)+)"))

    def tag_version(self, tag: str) -> Version:
        match = self.tag_re().fullmatch(tag)
        if not match:
            die(f"{tag} is not a {self.name} release tag (format {self.tag})")
        return parse_version(match.group(1))

    def tags(self) -> list[tuple[Version, str]]:
        """The release tags in the mirror, oldest first. Pre-releases do not match."""
        pattern = self.tag_re()
        result = []
        for tag in out(["tag", "-l"], mirror(self)).splitlines():
            if (match := pattern.fullmatch(tag)) and not (self.exclude and re.search(self.exclude, tag)):
                result.append((parse_version(match.group(1)), tag))
        return sorted(result)


def project_names() -> list[str]:
    return sorted(p.parent.name for p in ROOT.glob("*/project.json"))


def projects(names: Sequence[str]) -> list[Project]:
    return [Project.load(n) for n in (names or project_names())]


def write_index() -> None:
    """index.json: per project, the release series and their files with bounds."""
    index: dict[str, Any] = {}
    for project in projects([]):
        series = []
        for s in project.releases():
            files = []
            for f in project.files(s):
                p = project.patch(subject_of(f)) or Patch(subject_of(f))
                files.append({"file": f.relative_to(ROOT).as_posix(), "since": p.since, "until": p.until})
            series.append({"name": s.name, "since": s.since, "until": s.until, "patches": files})
        index[project.name] = {"series": series}
    (ROOT / INDEX).write_text(json.dumps(index, indent=2) + "\n")


# --- mirrors and worktrees ---------------------------------------------------

_fetched: set[str] = set()


def mirror(project: Project) -> Path:
    """A bare clone of upstream in the cache, fetched once per run."""
    path = cache_dir() / "mirrors" / f"{project.name}.git"
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        git(["clone", "--bare", project.upstream, str(path)], path.parent)
        # Upstream's branches go to origin/*, so a fetch never prunes ww/* branches.
        git(["config", "remote.origin.fetch", "+refs/heads/*:refs/remotes/origin/*"], path)
        git(["config", "core.logAllRefUpdates", "false"], path)
        _fetched.discard(project.name)
    if project.name not in _fetched and not os.environ.get("WEASELWAY_PATCHES_OFFLINE"):
        git(["fetch", "--prune", "--tags", "--force", "origin"], path)
        _fetched.add(project.name)
    return path


def upstream_head(project: Project) -> str:
    return out(["rev-parse", f"refs/remotes/origin/{project.branch}"], mirror(project))


def worktree_path(project: Project, series: str) -> Path:
    return cache_dir() / "work" / project.name / series


def in_progress(wt: Path) -> bool:
    """Whether a git am (or rebase) waits in the worktree."""
    for name in ("rebase-apply", "rebase-merge"):
        path = Path(out(["rev-parse", "--git-path", name], wt))
        if (path if path.is_absolute() else wt / path).exists():
            return True
    return False


def unexported(project: Project, series: str, wt: Path) -> list[str]:
    """Subjects committed in a worktree that the series' files lack."""
    mine = out(["log", "--format=%s", "HEAD", "--not", "--remotes=origin", "--tags"], wt).splitlines()
    have = set(project.subjects(series)) if (project.dir / series).exists() else set()
    return [s for s in mine if s not in have]


def prepare(project: Project, series: str, base: str, files: Sequence[Path]) -> Path:
    """A fresh worktree of the series: base with the files applied."""
    m = mirror(project)
    wt = worktree_path(project, series)
    if wt.exists():
        if in_progress(wt) or out(["status", "--porcelain"], wt):
            die(f"{wt} has work in progress", [f"finish it with `{CMD} continue`, or clean the worktree"])
        if lost := unexported(project, series, wt):
            die(f"{wt} has commits that are not exported: {'; '.join(lost)}", [f"{CMD} export {project.name} {series}"])
        git(["worktree", "remove", "--force", str(wt)], m)
    git(["worktree", "prune"], m)
    wt.parent.mkdir(parents=True, exist_ok=True)
    git(["worktree", "add", "-f", "-B", f"ww/{series}", str(wt), f"{base}^{{commit}}"], m)
    if files:
        r = am(wt, files)
        if r.returncode != 0:
            git(["am", "--abort"], wt, check=False)
            die(f"{project.name} {series} does not apply to {base}:\n{r.stdout.strip()}")
    return wt


def am(wt: Path, files: Sequence[Path]) -> subprocess.CompletedProcess[str]:
    return git(["am", "-3", "--keep-cr", *map(str, files)], wt, check=False)


def export(project: Project, series: str, wt: Path, base: str) -> list[str]:
    """Writes the worktree's commits on base as the series' files; returns their subjects.

    New subjects get an entry in project.patches (not saved here).
    """
    if in_progress(wt):
        die(f"{wt} is in the middle of a git am or rebase", [f"finish it, then `{CMD} continue`"])
    subjects = out(["log", "--reverse", "--format=%s", f"{base}^{{commit}}..HEAD"], wt).splitlines()
    with tempfile.TemporaryDirectory() as tmp:
        git(
            [
                "format-patch",
                "--zero-commit",
                "--no-signature",
                "-N",
                "--abbrev=12",
                "-o",
                tmp,
                f"{base}^{{commit}}..HEAD",
            ],
            wt,
        )
        dest = project.dir / series
        shutil.rmtree(dest, ignore_errors=True)
        dest.mkdir(parents=True)
        for f in sorted(Path(tmp).iterdir()):
            shutil.move(f, dest / f.name)
    for subject in subjects:
        if project.patch(subject) is None:
            project.patches.append(Patch(subject))
    return subjects


# --- state of a stopped command ----------------------------------------------


def state_file() -> Path:
    return cache_dir() / "state.json"


def load_state() -> dict[str, Any] | None:
    path = state_file()
    return json.loads(path.read_text()) if path.exists() else None


def save_state(state: dict[str, Any]) -> None:
    state_file().parent.mkdir(parents=True, exist_ok=True)
    state_file().write_text(json.dumps(state, indent=2) + "\n")


def clear_state() -> None:
    state_file().unlink(missing_ok=True)


def stop(project: Project, series: str, wt: Path, result: subprocess.CompletedProcess[str], what: str) -> NoReturn:
    output = (result.stdout + result.stderr).strip()
    failed = re.search(r"Patch failed at \d+ (.*)", output)
    files = out(["diff", "--name-only", "--diff-filter=U"], wt).splitlines()
    if not files:
        files = sorted(set(re.findall(r"error: patch failed: (.+?):\d+", output)))
    subject = failed.group(1).strip() if failed else "?"
    raise Stopped(
        f"{what}: {subject!r} does not apply to {project.name} {series}",
        [
            f"resolve the conflict in {wt}" + (f" ({', '.join(files)})" if files else ""),
            f"`git add` the files there, then `{CMD} continue`",
            f"or, if the patch does not belong there: {CMD} skip {project.name} {series} {shlex.quote(subject)} --why '...'",
        ],
        {"project": project.name, "series": series, "patch": subject, "files": files, "output": output[-4000:]},
    )


def run_am(project: Project, series: str, wt: Path, files: Sequence[Path], state: dict[str, Any], what: str) -> None:
    save_state(state)
    r = am(wt, files)
    if r.returncode != 0:
        stop(project, series, wt, r, what)


# --- commands ----------------------------------------------------------------


def source_file(project: Project, target: Series, subject: str) -> Path | None:
    """The file of a patch in the series closest to target: newer ones first."""
    order = project.ordered()
    i = order.index(target)
    for s in [*order[:i][::-1], *order[i + 1 :]]:
        for f in project.files(s):
            if subject_of(f) == subject:
                return f
    return None


def sync(project: Project) -> None:
    for target in project.ordered():
        have = set(project.subjects(target))
        picks = []
        for subject in project.wanted(target):
            if subject not in have and (f := source_file(project, target, subject)):
                picks.append(f)
        if not picks:
            continue
        print(f"{project.name} {target.name}: picking {len(picks)} patch(es)")
        wt = prepare(project, target.name, target.base, project.files(target))
        state = {"op": "sync", "project": project.name, "series": target.name, "base": target.base}
        run_am(project, target.name, wt, picks, state, "sync")
        finish_sync(project, state, wt)
    write_index()


def finish_sync(project: Project, state: dict[str, Any], wt: Path) -> None:
    export(project, state["series"], wt, state["base"])
    project.save()
    clear_state()


def port(project: Project, ref: str) -> None:
    """Moves a series onto a release tag, or main onto upstream's HEAD, then syncs."""
    m = mirror(project)
    split = None
    if ref == "HEAD":
        target = project.find_series(MAIN)
        source = target
        target = Series(MAIN, upstream_head(project))
    else:
        version = project.tag_version(ref)
        git(["rev-parse", "--verify", f"refs/tags/{ref}^{{commit}}"], m)
        name = project.unit_of(version)
        cover = project.covering(version)
        newer = [s for s in project.releases() if parse_version(s.since or "0") > version]
        mains = [s for s in project.series if s.is_main]
        # Newer series lead: their patches are the closest to the new release.
        closest = next(iter(newer or mains or project.releases()[-1:]), None)
        if cover is not None and cover.name == name:
            source, target = cover, Series(name, ref, cover.since, cover.until)
        elif cover is not None:
            # The series covers several units, and this one needs its own files.
            source, target, split = closest or cover, Series(name, ref, name, cover.until), cover.name
        else:
            if closest is None:
                die(f"{project.name} has no series to port from")
            source, until = closest, newer[0].since if newer else project.next_unit(version)
            target = Series(name, ref, name, until)
    files = [
        f
        for f in project.files(source)
        if ((p := project.patch(subject_of(f))) is None or p.wants(target))
        and not project.skipped(target.name, subject_of(f))
    ]
    print(f"{project.name}: porting {source.name} to {ref} as {target.name}")
    wt = prepare(project, target.name, target.base, [])
    state = {
        "op": "port",
        "project": project.name,
        "series": target.name,
        "base": target.base,
        "ref": ref,
        "target": asdict(target),
        "split": split,
        "subjects": [subject_of(f) for f in files],
    }
    run_am(project, target.name, wt, files, state, f"port to {ref}")
    finish_port(project, state, wt)


def finish_port(project: Project, state: dict[str, Any], wt: Path) -> None:
    target = Series(**state["target"])
    applied = export(project, target.name, wt, target.base)
    if state["ref"] == "HEAD":
        tags = project.tags()
        until = project.next_unit(tags[-1][0]) if tags else None
        why = "upstream main has it"
    else:
        until = version_text(project.tag_version(state["ref"]))
        why = f"upstream has it from {state['ref']}"
    for subject in state["subjects"]:
        p = project.patch(subject)
        if subject in applied or p is None or project.skipped(target.name, subject) or until is None:
            continue
        if p.until is None or parse_version(until) < parse_version(p.until):
            print(f"{project.name}: {subject!r} came out empty, until {until}")
            p.until = until
            p.why = p.why or why
    project.series = [s for s in project.series if s.name != target.name] + [target]
    if state["split"]:
        project.find_series(state["split"]).until = target.name
    project.validate()
    project.save()
    clear_state()
    sync(project)


def import_patches(project: Project, source: str, series: str, meta: dict[str, str | None]) -> None:
    s = project.find_series(series)
    with tempfile.TemporaryDirectory() as tmp:
        files, upstream = fetch_source(project, source, Path(tmp))
        meta = {**meta, "upstream": meta.get("upstream") or upstream}
        wt = prepare(project, s.name, s.base, project.files(s))
        state = {
            "op": "import",
            "project": project.name,
            "series": s.name,
            "base": s.base,
            "before": project.subjects(s),
            "meta": meta,
        }
        run_am(project, s.name, wt, files, state, "import")
    finish_import(project, state, wt)


def finish_import(project: Project, state: dict[str, Any], wt: Path) -> None:
    subjects = export(project, state["series"], wt, state["base"])
    for subject in subjects:
        if subject not in state["before"] and (p := project.patch(subject)):
            for key, value in state["meta"].items():
                if value is not None:
                    setattr(p, key, value)
            print(f"{project.name} {state['series']}: imported {subject!r}")
    project.save()
    write_index()
    clear_state()
    print(f"next: {CMD} sync {project.name}")


def fetch_source(project: Project, source: str, tmp: Path) -> tuple[list[Path], str | None]:
    """Patch files from a path, an upstream commit, or a URL; and the commit."""
    if Path(source).exists():
        return [Path(source).resolve()], None
    if re.fullmatch(r"[0-9a-f]{7,40}", source):
        m = mirror(project)
        sha = out(["rev-parse", "--verify", f"{source}^{{commit}}"], m)
        git(["format-patch", "-1", "--zero-commit", "--no-signature", "-N", "-o", str(tmp), sha], m)
        return sorted(tmp.iterdir()), sha
    if re.match(r"https?://", source):
        url = source.rstrip("/")
        if re.search(r"(/pull/\d+|/commit/[0-9a-f]+|/merge_requests/\d+)$", url):
            url += ".patch"
        path = tmp / "import.patch"
        with urllib.request.urlopen(url, timeout=60) as response:
            path.write_bytes(response.read())
        return [path], None
    die(f"{source} is not a file, a commit or a URL")


def applies(project: Project, rev: str, files: Sequence[Path]) -> bool:
    """Whether the files apply to rev one after another, without 3-way merge."""
    m = mirror(project)
    with tempfile.TemporaryDirectory() as tmp:
        env = {"GIT_INDEX_FILE": str(Path(tmp) / "index")}
        git(["read-tree", f"{rev}^{{tree}}"], m, env=env)
        return all(git(["apply", "--cached", str(f)], m, check=False, env=env).returncode == 0 for f in files)


@dataclass
class Finding:
    project: str
    kind: str  # "port": run port with ref; "released": set until to ref's version
    ref: str
    detail: str
    subject: str | None = None


def check(project: Project) -> list[Finding]:
    findings = []
    tags = project.tags()
    for s in project.releases():
        in_range = [t for t in tags if s.contains(t[0])]
        if not in_range or in_range[-1][1] == s.base:
            continue
        version, tag = in_range[-1]
        if not applies(project, tag, project.files_for(s, version)):
            findings.append(Finding(project.name, "port", tag, f"series {s.name} does not apply to {tag}"))
    releases = project.releases()
    if releases:
        top = parse_version(releases[-1].until or "0")
        newest: dict[str, str] = {}
        for version, tag in tags:
            if version >= top:
                newest[project.unit_of(version)] = tag
        for unit, tag in newest.items():
            findings.append(Finding(project.name, "port", tag, f"no series covers {unit} ({tag})"))
    if any(s.is_main for s in project.series):
        main = project.find_series(MAIN)
        head = upstream_head(project)
        if head != main.base and not applies(project, head, project.files(main)):
            findings.append(Finding(project.name, "port", "HEAD", f"main does not apply to upstream {head[:12]}"))
    m = mirror(project)
    for p in project.patches:
        if p.upstream and p.until is None:
            containing = git(["tag", "--contains", p.upstream], m, check=False).stdout.split()
            released = sorted((project.tag_version(t), t) for t in containing if project.tag_re().fullmatch(t))
            if released:
                tag = released[0][1]
                findings.append(Finding(project.name, "released", tag, f"{tag} contains {p.subject!r}", p.subject))
    return findings


def update(names: Sequence[str], report_path: Path | None) -> int:
    """check, then port each finding; conflicts are reported, not left behind."""
    report: dict[str, list[dict[str, Any]]] = {"changed": [], "conflicts": []}
    for name in names or project_names():
        # A port can uncover the next finding (a split series fails on an older
        # release), so check again until a round brings nothing new.
        seen: set[tuple[str, str]] = set()
        while todo := [f for f in check(Project.load(name)) if (f.kind, f.ref) not in seen]:
            seen |= {(f.kind, f.ref) for f in todo}
            update_findings(todo, report)
    print(json.dumps(report, indent=2))
    if report_path:
        report_path.write_text(json.dumps(report, indent=2) + "\n")
    return 0


def update_findings(findings: list[Finding], report: dict[str, list[dict[str, Any]]]) -> None:
    for finding in findings:
        project = Project.load(finding.project)
        if finding.kind == "released":
            p = project.patch(finding.subject or "")
            if p is not None:
                p.until = version_text(project.tag_version(finding.ref))
                p.why = p.why or f"upstream has it from {finding.ref}"
                project.save()
                write_index()
            report["changed"].append(asdict(finding))
            continue
        try:
            port(project, finding.ref)
            report["changed"].append(asdict(finding))
        except Stopped as e:
            print(f"{e}", file=sys.stderr)
            report["conflicts"].append({**asdict(finding), **e.details})
            abort()


def abort() -> None:
    """Drops a stopped command: its worktree and state. Files written so far stay."""
    state = load_state()
    if state is None:
        return
    project = Project.load(state["project"])
    wt = worktree_path(project, state["series"])
    if wt.exists():
        git(["am", "--abort"], wt, check=False)
        git(["worktree", "remove", "--force", str(wt)], mirror(project), check=False)
    clear_state()


def resume(state: dict[str, Any]) -> None:
    project = Project.load(state["project"])
    wt = worktree_path(project, state["series"])
    if in_progress(wt):
        r = git(["am", "--continue"], wt, check=False)
        if r.returncode != 0:
            stop(project, state["series"], wt, r, state["op"])
    if state["op"] == "sync":
        finish_sync(project, state, wt)
        sync(project)
    elif state["op"] == "port":
        finish_port(project, state, wt)
    elif state["op"] == "import":
        finish_import(project, state, wt)


def skip(project: Project, series: str, subject: str, why: str) -> None:
    if not project.skipped(series, subject):
        project.skips.append(Skip(series, subject, why))
    project.save()
    state = load_state()
    if state and state["project"] == project.name and state["series"] == series:
        wt = worktree_path(project, series)
        if in_progress(wt):
            r = git(["am", "--skip"], wt, check=False)
            if r.returncode != 0:
                stop(project, series, wt, r, state["op"])
        resume(state)
    else:
        write_index()


def status(project: Project) -> None:
    print(f"{project.name} ({project.upstream})")
    for s in project.ordered():
        have = project.subjects(s)
        wanted = project.wanted(s)
        span = "upstream main" if s.is_main else f"{s.since} <= v < {s.until}"
        print(f"  {s.name:8} {span:24} on {s.base[:12]:12} {len(have)} patches")
        for subject in wanted:
            if subject not in have:
                print(f"    missing: {subject}")
        for subject in have:
            if subject not in wanted:
                print(f"    not wanted (range or skip): {subject}")
    for p in project.patches:
        if not any(p.subject in project.subjects(s) for s in project.series):
            print(f"  in no series: {p.subject}")


# --- main --------------------------------------------------------------------


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("status", help="series, missing patches, a stopped command")
    p.add_argument("projects", nargs="*")
    p = sub.add_parser("checkout", help="a worktree with a series, to change it")
    p.add_argument("project")
    p.add_argument("series")
    p = sub.add_parser("export", help="write a worktree's commits back as the series")
    p.add_argument("project")
    p.add_argument("series")
    p = sub.add_parser("import", help="add patches from a file, an upstream commit or a URL")
    p.add_argument("project")
    p.add_argument("source")
    p.add_argument("--series", default=MAIN)
    p.add_argument("--since")
    p.add_argument("--until")
    p.add_argument("--why")
    p = sub.add_parser("sync", help="copy each patch to every series that wants it")
    p.add_argument("projects", nargs="*")
    sub.add_parser("continue", help="go on after resolving a conflict")
    sub.add_parser("abort", help="drop a stopped command and its worktree")
    p = sub.add_parser("port", help="move a series onto a release tag, or main onto HEAD")
    p.add_argument("project")
    p.add_argument("ref")
    p = sub.add_parser("check", help="what needs a port")
    p.add_argument("projects", nargs="*")
    p.add_argument("--json", action="store_true")
    p = sub.add_parser("update", help="check and port everything; for CI")
    p.add_argument("projects", nargs="*")
    p.add_argument("--report", type=Path)
    p = sub.add_parser("skip", help="keep a patch off a series")
    p.add_argument("project")
    p.add_argument("series")
    p.add_argument("subject")
    p.add_argument("--why", required=True)
    p = sub.add_parser("bound", help="set a patch's version range or reason")
    p.add_argument("project")
    p.add_argument("subject")
    p.add_argument("--since")
    p.add_argument("--until")
    p.add_argument("--why")
    p.add_argument("--upstream")
    p = sub.add_parser("remove", help="delete a series")
    p.add_argument("project")
    p.add_argument("series")
    sub.add_parser("index", help=f"rewrite {INDEX}")
    args = parser.parse_args(argv)

    try:
        state = load_state()
        if state and args.command not in ("continue", "abort", "skip", "status", "check"):
            die(
                f"{state['op']} of {state['project']} {state['series']} is stopped",
                [f"`{CMD} continue` after resolving it, or `{CMD} abort`"],
            )
        if args.command == "status":
            for project in projects(args.projects):
                status(project)
            if state:
                print(
                    f"stopped: {state['op']} of {state['project']} {state['series']} in {worktree_path(Project.load(state['project']), state['series'])}"
                )
        elif args.command == "checkout":
            project = Project.load(args.project)
            s = project.find_series(args.series)
            wt = prepare(project, s.name, s.base, project.files(s))
            print(wt)
            print(f"commit there, then: {CMD} export {project.name} {s.name}")
        elif args.command == "export":
            project = Project.load(args.project)
            s = project.find_series(args.series)
            export(project, s.name, worktree_path(project, s.name), s.base)
            project.save()
            write_index()
        elif args.command == "import":
            meta = {"since": args.since, "until": args.until, "why": args.why}
            import_patches(Project.load(args.project), args.source, args.series, meta)
        elif args.command == "sync":
            for project in projects(args.projects):
                sync(project)
        elif args.command == "continue":
            if state is None:
                die("nothing is stopped")
            resume(state)
        elif args.command == "abort":
            abort()
        elif args.command == "port":
            port(Project.load(args.project), args.ref)
        elif args.command == "check":
            findings = [f for project in projects(args.projects) for f in check(project)]
            if args.json:
                print(json.dumps([asdict(f) for f in findings], indent=2))
            else:
                for f in findings:
                    print(f"{f.project}: {f.detail} -> {f.kind} {f.ref}")
            return 1 if findings else 0
        elif args.command == "update":
            return update(args.projects, args.report)
        elif args.command == "skip":
            skip(Project.load(args.project), args.series, args.subject, args.why)
        elif args.command == "bound":
            project = Project.load(args.project)
            entry = project.patch(args.subject) or die(f"{project.name} has no patch {args.subject!r}")
            for key in ("since", "until", "why", "upstream"):
                if (value := getattr(args, key)) is not None:
                    setattr(entry, key, value or None)
            project.save()
            write_index()
        elif args.command == "remove":
            project = Project.load(args.project)
            s = project.find_series(args.series)
            project.series.remove(s)
            shutil.rmtree(project.dir / s.name, ignore_errors=True)
            project.save()
            write_index()
        elif args.command == "index":
            write_index()
    except Stopped as e:
        print(f"stopped: {e}", file=sys.stderr)
        for hint in e.hints:
            print(f"  {hint}", file=sys.stderr)
        return 2
    except PatchError as e:
        print(f"error: {e}", file=sys.stderr)
        for hint in e.hints:
            print(f"  {hint}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
