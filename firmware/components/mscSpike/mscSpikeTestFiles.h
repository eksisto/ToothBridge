#pragma once

// Compatibility files written into a freshly built internal volume.
//
// Pure test fixtures: they exist so a host that mounts the volume can check
// long names, UTF-8 names, directories and binary content without needing a
// file transfer first. Kept apart from the volume lifecycle so "the volume
// works" and "these bytes are readable" fail separately.
namespace mscfiles {

// Writes README.TXT, IMAGE.BMP, PATTERN.BIN and the name-encoding fixtures under
// the drive registered with mscdisk::bind(). Assumes the volume is mounted.
void createTestFiles();

}  // namespace mscfiles
