"""Find retained build inputs and resolve paths recorded by earlier builds."""

from pathlib import Path
import re


LEGACY_CACHE_PATH = re.compile(
    r"/(?:Users|home)/[^/\s]+/\.cache/(llvm-all|piper-llvm)(?=/|$)"
)
LEGACY_HOME_PATH = re.compile(r"/(?:Users|home)/[^/\s]+(?=/|$)")


def build_input(project: Path, name: str, *, legacy_root: str = "recovered") -> Path:
    canonical = project / "build-work/inputs" / name
    legacy = project / legacy_root / name
    if canonical.exists() or not legacy.exists():
        return canonical
    return legacy


def windows_target_resources(project: Path, workspace: Path) -> Path:
    relative = Path("targets/x86_64-windows-gnu")
    staged = workspace / "overlay/root" / relative
    if (staged / "lib/zigc.lib").is_file():
        return staged
    return build_input(project, "llvm-all") / "inmemory/payload/root" / relative


def relocate(value: str, project: Path) -> str:
    for name in ("llvm-all", "piper-llvm", "zig-assets", "zig-global", "zig-local"):
        legacy = str(project / "recovered" / name)
        value = re.sub(re.escape(legacy) + r"(?=/|$)", lambda _: str(build_input(project, name)), value)
    return LEGACY_CACHE_PATH.sub(lambda match: str(build_input(project, match.group(1))), value)


def recorded_home_paths(value: str) -> set[str]:
    return set(LEGACY_HOME_PATH.findall(value))
