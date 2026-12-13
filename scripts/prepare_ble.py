"""PlatformIO post-upload hook. Unlinked builds can still be prepared in Console."""
from pathlib import Path
import subprocess

Import("env")


def prepare_board(source, target, env):
    project = Path(env.subst("$PROJECT_DIR"))
    if not (project / ".flova-project.json").is_file():
        print("Prepare over USB in Flova Console or run flova project link.")
        return
    subprocess.run(["flova", "prepare", "--port", env.subst("$UPLOAD_PORT")],
                   cwd=project, check=True)


env.AddPostAction("upload", prepare_board)
