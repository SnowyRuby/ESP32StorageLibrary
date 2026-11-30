# ESP32StorageLibrary

> **AI disclosure:** This project was made with AI assistance (ChatGPT/Codex).

An Arduino library for ESP32 projects using the built-in SD card over SPI.

The current library version is **1.0.0**. The compiled library version is available as `ESP32_STORAGE_LIBRARY_VERSION` or through `StorageLibrary.version()`. These values come from the library header and are suitable for reporting in firmware handshakes. Keep the version macros and `library.properties` version in sync when preparing a release.

## Version 1.1.0: source-preserving ZIP creation

`createZip(sources, sourceCount, destinationZip, compress, compressionLevel, progress, context)` creates a ZIP without deleting its source files or folders. Each `ESP32StorageZipSource` supplies an absolute `sourcePath` and a relative `entryName` (without a trailing slash). Store and DEFLATE stream data in 512-byte chunks. The callback receives bytes and entry progress; return `true` to continue or `false` to cancel. The synchronous call verifies CRCs and sizes before committing the destination. Existing destinations are refused and only operation-owned staging is removed on failure or cancellation.

Run it with exclusive filesystem mutation access. A background worker needs at least a 24 KiB stack for DEFLATE. Cancellation is cooperative between filesystem/compression calls. Limits are 16 selected roots, 128 total entries, 32 immediate children per directory, depth 16, 240-byte filesystem paths, 255-byte ZIP entry names, and ZIP32 sizes. Empty directories are retained. Reserved system descendants are skipped, and unsafe or overlapping selections and colliding archive names are rejected.

**The existing `archiveFolder()` and `archiveFolderCompressed()` still remove their source folder after success. Use `createZip()` when sources must be kept.**

See [CHANGELOG.md](CHANGELOG.md) for release notes. Older releases remain available from [GitHub Releases](https://github.com/SnowyRuby/ESP32StorageLibrary/releases) and the Arduino Library Manager version selector after indexing.

## Quick start

```cpp
#include <ESP32StorageLibrary.h>

void setup() {
  Serial.begin(115200);
  if (!ESP32Storage.begin(5, 18, 19, 23)) {
    Serial.println(ESP32Storage.lastError());
    return;
  }
  ESP32Storage.createFile("/hello.txt", "Hello\n");
}
```

The `begin()` pin order is chip select, clock, MISO, MOSI. Change the example pins to match your wiring. To mount SD using an SPI bus initialized elsewhere, call `StorageLibrary.SD.begin(cs, spi, frequency)`; the library does not reconfigure that caller-owned bus.

The library also exposes named built-in instances: use `StorageLibrary.SD.begin(cs, sck, miso, mosi)` for SD, or `StorageLibrary.LittleFS.begin()` for internal flash. `StorageLibrary.SD.end()` unmounts SD so it can be mounted again cleanly after removal. LittleFS mounting does not format by default; `StorageLibrary.LittleFS.begin(true)` opts into formatting the LittleFS partition if mounting fails, which erases its contents. The original `ESP32Storage` SD instance remains available.

For applications that need SD/LittleFS failover, call `StorageLibrary.beginStorage(cs, sck, miso, mosi)` once, then `StorageLibrary.writeWithFallback(data)` for each record. When another device such as a TFT already owns the SPI bus, initialize that bus in your sketch and pass its pointer as the final argument with `StorageLibrary.beginStorage(cs, sck, miso, mosi, frequency, false, &spi)`; the library uses the supplied bus for the initial SD mount and later SD retries without reconfiguring its pins. The original pin-based call remains available. It writes each record as a separate `.dat` file under `/StorageLibraryBackup` on SD; if SD is unavailable, it queues the record in LittleFS. Call `StorageLibrary.syncBackup()` periodically to retry the SD connection and transfer queued files. A queued LittleFS file is removed only after its SD copy is verified. `StorageLibrary.isSDReady()` and `StorageLibrary.isLittleFSReady()` report mount status. This function is for records, not for writing to an arbitrary destination path.

For a PC file-transfer session over USB serial, call `StorageLibrary.beginHostSession()` before handling PC commands. It syncs queued records when SD is available, then pauses automatic SD remount/replay. For a resumable transfer, use `StorageLibrary.beginHostSession(true)` to defer replay until the pending transfer is resolved; `writeWithFallback(data)` continues queueing application records in LittleFS. `StorageLibrary.deferQueueReplay(true)` and `deferQueueReplay(false)` set or clear this hold. While replay is deferred, `syncBackup()` returns false and keeps the queue intact. After a transfer is resolved, clear the hold or end the host session to resume replay. `syncBackup(true)` allows an explicit replay during an active host session only when replay is not deferred. If SD is unavailable after the host session, queued records remain in LittleFS for later retry. Use the relevant `StorageLibrary.SD` or `StorageLibrary.LittleFS` backend for PC file commands; ordinary sensor-record writes should go through `writeWithFallback()`.

## Copy files between a PC and the ESP32

To browse the SD card from a PC and copy files or folders over the board's USB serial COM port, install the separate [**ESP32PcSession** Arduino library](https://github.com/SnowyRuby/ESP32PcSession) as well as this library. `ESP32StorageLibrary` provides the session-aware LittleFS fallback; `ESP32PcSession` provides the serial server and transfer protocol. The matching Windows app and firmware example are in the ESP32 Serial File Manager project. The ESP32 does not appear as a Windows drive; use the companion app. Download the Windows PC program from [boardfiles.co.uk](https://boardfiles.co.uk).

`ESP32StorageLibrary` also provides `copyPath(source, destination)`, `renamePath(source, destination)`, and `movePath(source, destination)` for operations within the same mounted filesystem. Rename keeps the item in its current folder and changes its name; move changes folders while keeping the item's name. `ESP32PcSession` exposes these as `COPY`, `RENAME`, and `MOVE` protocol requests, so copying or moving stays on the ESP32 and does not route file data through the PC. Copying is recursive and refuses to overwrite an existing destination.

## Hardware testing

This library has only been tested on the **ESP32 Dev Module**. Other ESP32 boards have not been tested.

## Functions

- `createFolder()` creates a folder and any missing parent folders.
- `createFile()` creates a file and fails if it already exists.
- `appendFile()` adds data to a file.
- `overwriteFile()` replaces a file's contents or creates the file.
- `deleteFile()` removes a file.
- `deleteFolder()` recursively removes a folder and its contents.
- `copyPath()` copies a file or folder tree without overwriting an existing destination.
- `renamePath()` changes a file or folder's name in its current folder without overwriting an existing destination.
- `movePath()` moves a file or folder to another folder while keeping its name and without overwriting an existing destination.
- `wipeSDCard()` removes every file and folder from the mounted SD card.
- `archiveFolder()` creates a ZIP using Store mode (no compression).
- `archiveFolderCompressed()` creates a ZIP using DEFLATE compression.
- `unarchiveFolder()` extracts Store and DEFLATE ZIP entries.
- `lastError()` returns the latest error message.

Both archive functions remove the source folder after a successful archive. ZIP operations stream data in blocks; DEFLATE uses additional ESP32 heap memory. The implementation uses miniz 3.1.2; see `src/miniz/LICENSE`.

## Install

In Arduino IDE, choose **Sketch → Include Library → Add .ZIP Library...** and select `ESP32StorageLibrary.zip` (the archive contains one top-level `ESP32StorageLibrary` folder). Then open **File → Examples → ESP32StorageLibrary**.

## Examples and storage cleanup

The SD test examples **BasicTestSD**, **SDCardCheck**, **ZipRoundTripStore**, **ZipRoundTripCompressed**, **LargeFileTest**, and **ZipErrorHandling** call `StorageLibrary.SD.wipeSDCard()` after a successful mount when the test finishes or a handled test step fails. This erases **every file and folder** on the card; it does not restore the card's prior contents. Each sketch prints this warning in Serial Monitor before testing. If the card cannot be mounted, the example reports that the wipe was skipped. A power loss or device crash can interrupt cleanup. The starter sketches, LittleFS examples, and SD/LittleFS fallback example do not wipe either filesystem.

- **BasicTestSD** exercises folder creation, file creation, append, overwrite, and Store-mode archiving on an SD card.
- **BasicTestLittleFS** runs the same basic operations using LittleFS on internal flash and cleans up only its own test folder.
- **SharedSPIStorage** shows SD/LittleFS fallback using an SPI bus initialized by the sketch or an existing display.
- **SDLittleFSFallback** demonstrates the library's `beginStorage()`, `writeWithFallback()`, and `syncBackup()` API. It queues sample records in LittleFS while SD is unavailable, then transfers and verifies them on SD when it returns before clearing the LittleFS queue.
- **SDCardCheck** checks SD mounting and basic file write, append, read-back, and delete operations.
- **ZipRoundTripStore** creates a ZIP without compression, extracts it, and compares the restored file with the original.
- **ZipRoundTripCompressed** repeats the ZIP round-trip using DEFLATE compression and reports the archive size.
- **LargeFileTest** writes and verifies a 32 KiB patterned file using 512-byte chunks.
- **ZipErrorHandling** checks that missing and invalid ZIP files are rejected and displays the reported errors.
- **LittleFSExample** demonstrates file operations and ZIP extraction using internal flash with LittleFS. It does not format or wipe LittleFS and removes only its own `/ESP32StorageLibraryExample` test folder.
- **StarterSD** is a minimal project starting point that mounts an SD card.
- **StarterLittleFS** is a minimal starting point that mounts LittleFS without formatting it.
- **StarterSDAndLittleFS** initializes both filesystems and provides `sdReady` and `littleFsReady` status flags.

The three `Starter...` sketches do not create test files or wipe storage; add your project code in `setup()` or `loop()`.

Open Serial Monitor at 115200 baud to see the test results. Change the CS, SCK, MISO, and MOSI pin constants for your hardware.

## Compatibility

Target: ESP32 Arduino core 3.x. Uses Arduino `FS`, `SD`, and `SPI` APIs.


## Licence and commercial use

This library is available under the [MIT License](LICENSE). You may use it in products you build and sell, modify it, and distribute it, provided you include the copyright and licence notice with copies or substantial portions of the library. Your own product code does not have to be open source under the MIT licence. Third-party dependencies keep their own licences and notices. The bundled miniz licence is preserved in [`src/miniz/LICENSE`](src/miniz/LICENSE).
