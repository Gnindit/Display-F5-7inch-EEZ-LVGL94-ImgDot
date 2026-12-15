"""Expose generated ESP-IDF bootloader linker scripts to PlatformIO.

S31/IDF 6.1 uses bootloader.memory.ld and bootloader.sections.ld.
"""
Import("env")

import os
from pathlib import Path

# The bootloader configures in a separate CMake directory. A relative sdkconfig
# path makes it silently use defaults instead of the application settings.
board = env.BoardConfig()
sdkconfig = Path(board.get("build.esp-idf.sdkconfig_path", "sdkconfig.s31"))
if not sdkconfig.is_absolute():
    sdkconfig = Path(env.subst("$PROJECT_DIR")) / sdkconfig
board.update("build.esp-idf.sdkconfig_path", str(sdkconfig.resolve()))

build_dir = env.subst("$BUILD_DIR")
bootloader_dir = os.path.join(build_dir, "bootloader", "ld")

env.Append(
    LIBPATH=[bootloader_dir],
    LINKFLAGS=[f"-L{bootloader_dir}"],
)