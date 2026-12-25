# P2P file sharing project

## Build

Requirements: GCC, POSIX threads, OpenSSL development headers and library.

```sh
make
```

This builds:
- `tracker` — tracker server, TCP port 9000.
- `peer` — peer file server, TCP port 9001.
- `downloader` — downloads a named file using tracker metadata.

Clean generated binaries:

```sh
make clean
```

## Run

Start the tracker:

```sh
./tracker
```

Start a peer in the directory containing the shared file:

```sh
./peer
```

Download from the tracker:

```sh
./downloader download 127.0.0.1 9000 test.txt downloaded.txt
```

The current implementation uses the existing line-based protocol in the source files. The peer port is configured in `src/peer/peer.c`; the tracker port is 9000.

## Notes

Run the tracker and peer in separate terminals. The peer currently serves files from its working directory. This repository branch is a working copy for finalization; it does not modify `master`.


The automated build workflow packages the project source and compiled executables as a GitHub Actions artifact.
