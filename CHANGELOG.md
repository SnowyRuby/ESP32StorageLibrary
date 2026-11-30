# ESP32StorageLibrary 1.1.0

## Added
- Source-preserving createZip() for selected files and folders on SD or LittleFS, with Store or DEFLATE compression.
- Streaming ZIP creation with progress reporting and cooperative cancellation.
- Validation before publishing the destination: CRC and size checks, existing-destination protection, and cleanup of operation-owned staging on failure or cancellation.

## Compatibility
- Existing archiveFolder() and archiveFolderCompressed() keep their existing behavior, including removing their source folder after successful archiving.
- createZip() keeps its sources. The caller must serialize filesystem mutations while it runs; use a worker with at least a 24 KiB stack for DEFLATE.
- Limits: 16 selected roots, 128 total entries, 32 immediate children per directory, 16 directory levels, and ZIP32 size limits.
