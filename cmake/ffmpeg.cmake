# Pin of the FFmpeg build fetched by tools/fetch-ffmpeg.ps1 and tools/fetch-ffmpeg.sh: the shared
# full build of FFmpeg 9.1 from gyan.dev (GPL v3), 104990867 bytes. It is used only on this machine
# and never redistributed (see THIRD_PARTY_NOTICES.md).
# The asset URL is https://github.com/GyanD/codexffmpeg/releases/download/<tag>/<asset>. That
# repository keeps every versioned release, while BtbN deletes its dated autobuilds after about two
# weeks and so breaks a pin. The release publishes the same SHA-256 as its asset digest.
# The scripts read these three values by regex, so keep each one on its own `set(...)` line. When
# changing the pin, update THIRD_PARTY_NOTICES.md as well.
set(TOX2_FFMPEG_RELEASE_TAG "9.1")
set(TOX2_FFMPEG_ASSET "ffmpeg-9.1-full_build-shared.zip")
set(TOX2_FFMPEG_SHA256 "d010a19b78d5eae62dca8d4c7f195acd56dae8ed6fb85f72821edd9437da2898")
