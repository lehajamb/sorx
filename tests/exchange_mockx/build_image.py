"""Build the exchange from tracked files at the exact external baseline revision."""

import argparse
from pathlib import Path
import subprocess


REVISION = "50436ddb2bbe1c7de187dc88f6431ce463158d53"
IMAGE = f"sorx-mockx:{REVISION}"


def build(repository: Path) -> None:
    sources = ["Dockerfile", "requirements.txt", "src", "templates", "examples", "configs/FIX44.xml"]
    archive = ["git", "-C", str(repository), "archive", "--format=tar", REVISION, *sources]
    command = ["docker", "build", "--label", f"org.opencontainers.image.revision={REVISION}", "-t", IMAGE, "-"]
    print(subprocess.list2cmdline(archive) + " | " + subprocess.list2cmdline(command), flush=True)
    with subprocess.Popen(archive, stdout=subprocess.PIPE) as source:
        subprocess.run(command, stdin=source.stdout, check=True)
        if source.wait():
            raise RuntimeError("could not export the pinned MockX build context")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mockx", type=Path)
    build(parser.parse_args().mockx)
