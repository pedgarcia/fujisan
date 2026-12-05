/*
 * Fujisan - Modern Atari Emulator
 * Copyright (c) 2025 Paulo Garcia (8bitrelics.com)
 * 
 * Licensed under the MIT License. See LICENSE file for details.
 */

#ifndef ZIPMEDIA_H
#define ZIPMEDIA_H

#include <QString>
#include <QStringList>

// Opens Atari media (disk images, executables, cartridges) stored inside .zip archives.
// Entries are extracted to Fujisan's cache folder so the resulting path stays valid
// across restarts and can be saved in settings like any other media path.
namespace ZipMedia {

bool isZipFile(const QString& path);
bool isSupportedMedia(const QString& fileName);
bool isDiskImage(const QString& fileName);

// Atari media entries in the archive, sorted by name. Empty on error or when none found.
QStringList mediaEntries(const QString& zipPath, QString* error = nullptr);

// Extracts one entry and returns its local path, or an empty string on error.
// An entry already extracted from the same archive is reused, keeping any writes
// the emulator made to it.
QString extractEntry(const QString& zipPath, const QString& entryName, QString* error = nullptr);

}

#endif // ZIPMEDIA_H
