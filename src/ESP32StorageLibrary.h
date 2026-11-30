#pragma once
#include <Arduino.h>
#include <FS.h>
#include <SD.h>
#include <SPI.h>
#include <esp_system.h>
#define ESP32_STORAGE_LIBRARY_VERSION "1.1.0"
#define ESP32_STORAGE_LIBRARY_VERSION_MAJOR 1
#define ESP32_STORAGE_LIBRARY_VERSION_MINOR 1
#define ESP32_STORAGE_LIBRARY_VERSION_PATCH 0

// One selected filesystem path and the relative name it should have in a ZIP.
// For a directory, entryName is the directory prefix for all its descendants.
struct ESP32StorageZipSource {
  const char *sourcePath;
  const char *entryName;
};

// Called synchronously by createZip(). Return true to continue or false to cancel.
// byte counts cover source reads plus the uncompressed CRC-validation pass.
using ESP32StorageZipProgressCallback = bool (*)(
    void *context, uint64_t bytesDone, uint64_t totalBytes,
    uint32_t entriesDone, uint32_t totalEntries);

class ESP32StorageLibrary {
public:
  // Uses the built-in SD filesystem. Call begin() with the SD pins first.
  ESP32StorageLibrary();
  bool begin(uint8_t csPin, int8_t sckPin, int8_t misoPin, int8_t mosiPin,
             uint32_t frequency = 4000000);
  // Mounts SD using a caller-initialized SPI bus shared with another device.
  bool begin(uint8_t csPin, SPIClass &spi, uint32_t frequency = 4000000);
  // Unmounts the built-in SD filesystem so it can be mounted again cleanly.
  bool end();
  // Mounts LittleFS when this instance is bound to LittleFS. Formatting is
  // opt-in; pass true only when you accept erasing the LittleFS partition.
  bool begin(bool formatOnFail = false);

  // Access the bound filesystem for operations not wrapped by this library.
  fs::FS &filesystem() { return _fs; }

  // Also supports another filesystem, such as LittleFS.
  explicit ESP32StorageLibrary(fs::FS &filesystem);

  bool createFolder(const String &path);
  bool createFile(const String &path, const String &contents = "");
  bool appendFile(const String &path, const String &contents);
  bool overwriteFile(const String &path, const String &contents);
  bool deleteFile(const String &path);
  bool deleteFolder(const String &path);
  // Copies files or folders within this filesystem. The destination must not exist.
  bool copyPath(const String &sourcePath, const String &destinationPath);
  // Renames a file or folder within its current folder. The destination must not exist.
  bool renamePath(const String &sourcePath, const String &destinationPath);
  // Moves a file or folder to another folder while keeping its name. Destination must not exist.
  bool movePath(const String &sourcePath, const String &destinationPath);

  // Permanently deletes every file and folder on the mounted filesystem.
  bool wipeSDCard();
  // Creates a ZIP Store archive without compression.
  bool archiveFolder(const String &sourceFolder, const String &destinationZip);
  // Creates a ZIP archive using standard DEFLATE compression.
  bool archiveFolderCompressed(const String &sourceFolder, const String &destinationZip,
                               int compressionLevel = 6);
  // Creates a source-preserving ZIP from selected files/folders on this
  // filesystem. Existing destinations are never replaced. The callback runs
  // during scanning, writing, CRC validation and before commit; returning
  // false cancels and removes only this operation's temporary files. Run this
  // synchronously from a worker task; DEFLATE requires a 24 KiB task stack.
  // The caller must serialize filesystem mutations for the operation's full
  // lifetime (including destination commit). Cancellation is cooperative at
  // filesystem/512-byte processing boundaries.
  bool createZip(const ESP32StorageZipSource *sources, size_t sourceCount,
                 const String &destinationZip, bool compress = false,
                 int compressionLevel = 6,
                 ESP32StorageZipProgressCallback progress = nullptr,
                 void *context = nullptr);
  // Extracts ZIP Store and DEFLATE entries.
  bool unarchiveFolder(const String &sourceZip, const String &destinationFolder);

  const String &lastError() const { return _lastError; }

private:
  fs::FS &_fs;
  String _lastError;
  bool setError(const String &message);
  bool archiveFolderInternal(const String &sourceFolder, const String &destinationZip,
                             bool compress, int compressionLevel);
  bool addFolderToZip(File &zip, const String &folder, const String &relative,
                      void *entries);
};

// Ready-to-use SD-backed instance: ESP32Storage.begin(cs, sck, miso, mosi)
extern ESP32StorageLibrary ESP32Storage;

// Named built-in filesystem instances. Example: StorageLibrary.SD.begin(...)
// or StorageLibrary.LittleFS.begin();
struct ESP32StorageBackends {
  ESP32StorageLibrary SD;
  ESP32StorageLibrary LittleFS;
  ESP32StorageBackends();
  static constexpr const char *version() { return ESP32_STORAGE_LIBRARY_VERSION; }

  // Starts both built-in filesystems. LittleFS is never formatted unless
  // formatLittleFSOnFail is explicitly true. Returns true if either mounts.
  bool beginStorage(uint8_t csPin, int8_t sckPin, int8_t misoPin, int8_t mosiPin,
                    uint32_t frequency = 4000000,
                    bool formatLittleFSOnFail = false,
                    SPIClass *sdSPI = nullptr);
  // Saves one record to SD, or queues it in LittleFS while SD is unavailable.
  // Each call creates its own .dat record under /StorageLibraryBackup on SD.
  bool writeWithFallback(const String &data);
  // Flushes queued records and starts a serial host session. SD remains
  // mounted for host file commands; writeWithFallback() queues app records.
  bool beginHostSession(bool deferQueueReplay = false);
  // Prevent queued sensor-record replay while a resumable transfer is pending.
  void deferQueueReplay(bool defer) { _queueReplayDeferred = defer; }
  // Ends the host session and resumes queued-record replay to SD.
  // If SD is unavailable, queued records remain in LittleFS for later retry.
  bool endHostSession();
  // Checks the SD mount and copies queued LittleFS records back to SD.
  bool syncBackup(bool allowHostSession = false);
  bool isSDReady() const { return _sdReady; }
  bool isLittleFSReady() const { return _littleFsReady; }
  bool isHostSessionActive() const { return _hostSessionActive; }
  const String &lastError() const { return _lastError; }

private:
  bool _sdReady = false;
  bool _littleFsReady = false;
  bool _started = false;
  bool _hostSessionActive = false;
  bool _queueReplayDeferred = false;
  uint8_t _csPin = 5;
  int8_t _sckPin = 18;
  int8_t _misoPin = 19;
  int8_t _mosiPin = 23;
  uint32_t _frequency = 4000000;
  SPIClass *_sdSPI = nullptr;
  uint32_t _lastSdAttempt = 0;
  String _lastError;

  bool refreshSD();
  bool queueBackupRecord(const String &data);
  bool transferQueuedRecord(const String &sourcePath);
  void markSDUnavailable();
};

extern ESP32StorageBackends StorageLibrary;
