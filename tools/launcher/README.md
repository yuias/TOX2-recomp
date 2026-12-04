# tox2-launcher

Builds the game from a player's decrypted disc folder and firmware update file in one run.

## Building the launcher

This section is for contributors. Building needs the Go version named in `go.mod`; players use the
released binary and need no Go.

Run these commands in `tools/launcher/`. A local build has no source commit or repository injected,
so pass `--source-repo` and `--source-ref` when running it (see `--help`).

```
CGO_ENABLED=0 GOOS=windows GOARCH=amd64 go build -trimpath -o tox2-launcher.exe .
CGO_ENABLED=0 GOOS=darwin GOARCH=arm64 go build -trimpath -o tox2-launcher-darwin-arm64 .
```

A release build also sets the version and the source it builds (the release workflow does this
from its own context, so no repository URL is committed):

```
-ldflags "-X main.version=<semver> -X main.sourceCommit=<full commit hash> -X main.sourceRepo=<repository URL>"
```

`tox2-launcher --version` prints these values, and `go version -m tox2-launcher.exe` shows the
`-trimpath` and `CGO_ENABLED=0` build settings.

### Third-party notices

`THIRD_PARTY_NOTICES.txt` holds the licence texts of the Go standard library and of every module
linked into the Windows and macOS binaries. It is embedded in the binary and printed by
`tox2-launcher --licenses`. Regenerate it after changing `go.mod` or the imports:

```
go run ./gen/notices
```

The generator reads the module cache (it downloads a missing module) and fails if a linked module has
no licence file. The release workflow regenerates the file and fails if it differs from the committed
one.

### Releases

Pushing a tag `launcher-v<semver>` builds both binaries from the tagged commit and attaches them,
their SHA-256 sums and `THIRD_PARTY_NOTICES.txt` to a GitHub Release. Pull requests that touch
`tools/launcher/` or `config/target.json` run the same checks without publishing.
