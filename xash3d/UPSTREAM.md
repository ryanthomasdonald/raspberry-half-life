# Where this engine comes from

Xash3D FWGS, https://github.com/FWGS/xash3d-fwgs, commit
`2ff75a9` (2026-12-25), GPL-3.0-or-later, with these submodules at the
commits upstream pins:

| Path | Commit |
|---|---|
| 3rdparty/MultiEmulator | e369abc23c49310b0f5e58f12fef6f46563b0d21 |
| 3rdparty/bzip2/bzip2 | 66c46b8c9436613fd81bc5d03f63a61933a4dcc3 |
| 3rdparty/extras/xash-extras | f1d05ec149e0d38e969d29ce6c07c8186ef352e8 |
| 3rdparty/libbacktrace/libbacktrace | 0b9b49cf4a2c9229fc052d6716e1528b2f23e91a |
| 3rdparty/libogg/libogg | 7cf42ea17aef7bc1b7b21af70724840a96c2e7d0 |
| 3rdparty/library_suffix | 15862369e10e5cd8621c261c86bb3b132f49f94e |
| 3rdparty/mainui | a247761a9c5bbedb6a274ef69c8803bef38d71b9 |
| 3rdparty/mainui/miniutl | 261460a7889a576c2b98fbc4c240a4e1d21b431d |
| 3rdparty/mpg123/mpg123 | 20c59b07437ea6908a5b7bcb9dc43cb2833c0dcd |
| 3rdparty/opus/opus | 82ac57d9f1aaf575800cf17373348e45b7ce6c0d |
| 3rdparty/opusfile/opusfile | 3ecc22aa0a4430f61c2403d57370a089536d197a |
| 3rdparty/vorbis/vorbis-src | bb4047de4c05712bf1fd49b9584c360b8e4e0adf |

Left out, because the Raspberry Pi build never uses them: the Android,
iOS, Sailfish, PS4, PS Vita and Switch ports, the OpenGL renderer (all but
`ref/gl/gl_export.h`, which the software renderer includes), mbedTLS
(HTTPS downloads), and the third-party libraries' tests and manuals.

The commit that added this file holds the untouched copies: compare with
it (`git log --reverse -- xash3d`) to see every change made for the Pi.
