# PlatformIO pre-build script for [env:tdeck-badimage] only (audit MR-6).
#
# The badimage env builds a rollback test image that aborts 10 s after boot.
# It must never be built or shipped by accident, so the build stops here
# unless AGENTDECK_ALLOW_BADIMAGE=1 is set:
#
#   AGENTDECK_ALLOW_BADIMAGE=1 pio run -e tdeck-badimage
import os
import sys

Import("env")  # noqa: F821  (provided by PlatformIO/SCons)

if os.environ.get("AGENTDECK_ALLOW_BADIMAGE") != "1":
    sys.stderr.write(
        "\n*** Refusing to build env:%s ***\n"
        "This is the rollback TEST image: it deliberately aborts 10 s after boot\n"
        "so the bootloader rolls back. Never flash or ship it to a real user.\n"
        "To build it on purpose (M6 rollback test with tools/ota.py --env tdeck-badimage):\n"
        "    AGENTDECK_ALLOW_BADIMAGE=1 pio run -e tdeck-badimage\n\n"
        % env["PIOENV"]  # noqa: F821
    )
    env.Exit(1)  # noqa: F821
