"""PlatformIO pre-script: reproducible, traceable builds.

* -ffile-prefix-map for the project dir (=.) and $HOME (=~)  -> the app image
  no longer depends on the directory the repo was checked out / built in
  (worktrees, CI, copies) and carries no local username.
* -D FW_GIT_SHA / FW_GIT_DIRTY  -> short commit + tracked-dirty flag baked into
  the firmware (fallback "unknown" when git is unavailable).
"""
import os
import subprocess

Import("env")  # noqa: F821  (provided by SCons/PlatformIO)

proj = env.subst("$PROJECT_DIR")  # noqa: F821


def _git(*args):
    try:
        return subprocess.check_output(["git", *args], cwd=proj, stderr=subprocess.DEVNULL,
                                       text=True).strip()
    except Exception:
        return None


sha = _git("rev-parse", "--short=8", "HEAD") or "unknown"
dirty = 0
if sha != "unknown":
    status = _git("status", "--porcelain", "--untracked-files=no")
    dirty = 1 if status else 0

# Overlapping maps (the project dir normally lives under $HOME) resolve
# differently in cc1 (last match wins) and gas's .debug_line dir table (first
# match wins), so the project map brackets the HOME map. A pre: script is the
# only place that reaches library objects too; build_flags must therefore not
# carry any -ffile-prefix-map of its own (it would land after these).
pmap = f"-ffile-prefix-map={proj}=."
flags = [pmap]
home = os.environ.get("HOME")
if home:
    flags.append(f"-ffile-prefix-map={home}=~")
flags.append(pmap)

env.Append(  # noqa: F821
    CCFLAGS=flags,
    CPPDEFINES=[("FW_GIT_SHA", env.StringifyMacro(sha)), ("FW_GIT_DIRTY", dirty)],  # noqa: F821
)
