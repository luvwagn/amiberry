# ZZ9000 subpicture engine

`sdk_media_subpicture.c` and `sdk_media_subpicture.h` are copied unchanged
from the ZZ9000 firmware (BlitterStudio/zz9000-firmware,
`ZZ9000_proto.sdk/ZZ9000OS/src/`, release v3.0.0-rc1, commit
be41f8ff515859d12693c902cd5c1d648565a7bf: pull request #360 plus #366's
filtered scaling). They are GPL-3.0-or-later, like Amiberry.

The engine parses DVD subpicture units and INDEX8 bitmaps, picks what a
picture shows from raw 33-bit PTS values, decodes the run-length data and
blends it into YUY2 or planar YCbCr rows. It includes only `<stdint.h>` and
`<string.h>`, so the emulator builds it as is
(`src/zz9000_sdk_subpicture_engine.cpp`) and draws the same pixels as the
card. The card's core-0 layer manager (`sdk_media_layer.c`), which needs the
card pool and the cache maintenance calls, is ported to C++ in
`src/zz9000_sdk_subpicture.cpp` instead.

To update, copy both files from the firmware commit that changes them and
note the commit here.
