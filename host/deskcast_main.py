"""PyInstaller entry point for the single-file `deskcast-host` executable."""
from deskcast_host.__main__ import main

if __name__ == "__main__":
    raise SystemExit(main())
