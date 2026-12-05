/*
 * Fujisan - Modern Atari Emulator
 * Copyright (c) 2025 Paulo Garcia (8bitrelics.com)
 *
 * Licensed under the MIT License. See LICENSE file for details.
 */

#include "zipmedia.h"
#include "miniz.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>
#include <cstring>

namespace {

const QStringList kDiskExtensions = {"atr", "xfd", "dcm"};
const QStringList kOtherExtensions = {"xex", "exe", "com", "car", "rom", "bin"};

// Atari media is tiny; anything bigger is not something we should load into memory.
const qint64 kMaxArchiveSize = 256LL * 1024 * 1024;
const quint64 kMaxEntrySize = 64ULL * 1024 * 1024;

void setError(QString* error, const QString& message)
{
    if (error) {
        *error = message;
    }
}

QString extensionOf(const QString& fileName)
{
    return QFileInfo(fileName).suffix().toLower();
}

// Zip entries may use either separator; only the last component is ever used on disk.
QString baseName(const QString& entryName)
{
    QString name = entryName;
    name.replace('\\', '/');
    return name.section('/', -1);
}

class ZipReader
{
public:
    ZipReader()
    {
        std::memset(&m_zip, 0, sizeof(m_zip));
    }

    ~ZipReader()
    {
        if (m_open) {
            mz_zip_reader_end(&m_zip);
        }
    }

    ZipReader(const ZipReader&) = delete;
    ZipReader& operator=(const ZipReader&) = delete;

    bool open(const QString& path, QString* error)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            setError(error, file.errorString());
            return false;
        }
        if (file.size() > kMaxArchiveSize) {
            setError(error, QStringLiteral("Archive is too large"));
            return false;
        }
        m_data = file.readAll();
        if (m_data.isEmpty()) {
            setError(error, QStringLiteral("Archive is empty"));
            return false;
        }
        if (!mz_zip_reader_init_mem(&m_zip, m_data.constData(), static_cast<size_t>(m_data.size()), 0)) {
            setError(error, QString::fromLatin1(mz_zip_get_error_string(mz_zip_get_last_error(&m_zip))));
            return false;
        }
        m_open = true;
        return true;
    }

    mz_uint count()
    {
        return mz_zip_reader_get_num_files(&m_zip);
    }

    bool stat(mz_uint index, mz_zip_archive_file_stat* st)
    {
        return mz_zip_reader_file_stat(&m_zip, index, st);
    }

    bool isMediaEntry(const mz_zip_archive_file_stat& st)
    {
        if (st.m_is_directory || st.m_is_encrypted || !st.m_is_supported) {
            return false;
        }
        const QString name = QString::fromUtf8(st.m_filename);
        // Skip resource-fork junk added by macOS Finder
        if (name.startsWith(QLatin1String("__MACOSX/")) || baseName(name).startsWith(QLatin1String("._"))) {
            return false;
        }
        return ZipMedia::isSupportedMedia(baseName(name));
    }

    QByteArray extract(mz_uint index, QString* error)
    {
        size_t size = 0;
        void* buffer = mz_zip_reader_extract_to_heap(&m_zip, index, &size, 0);
        if (!buffer) {
            setError(error, QString::fromLatin1(mz_zip_get_error_string(mz_zip_get_last_error(&m_zip))));
            return QByteArray();
        }
        QByteArray data(static_cast<const char*>(buffer), static_cast<int>(size));
        mz_free(buffer);
        return data;
    }

private:
    QByteArray m_data;
    mz_zip_archive m_zip;
    bool m_open = false;
};

QString cacheFolderFor(const QString& zipPath, const QString& entryName)
{
    QString base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (base.isEmpty()) {
        base = QDir::tempPath() + QStringLiteral("/Fujisan");
    }

    // A changed archive (size or timestamp) gets a fresh folder instead of a stale copy
    const QFileInfo info(zipPath);
    const QString key = info.absoluteFilePath() + '|' + QString::number(info.size()) + '|'
                      + QString::number(info.lastModified().toMSecsSinceEpoch()) + '|' + entryName;
    const QByteArray hash = QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex().left(16);

    return base + QStringLiteral("/zip/") + QString::fromLatin1(hash);
}

}

namespace ZipMedia {

bool isZipFile(const QString& path)
{
    return extensionOf(path) == QLatin1String("zip");
}

bool isDiskImage(const QString& fileName)
{
    return kDiskExtensions.contains(extensionOf(fileName));
}

bool isSupportedMedia(const QString& fileName)
{
    const QString ext = extensionOf(fileName);
    return kDiskExtensions.contains(ext) || kOtherExtensions.contains(ext);
}

QStringList mediaEntries(const QString& zipPath, QString* error)
{
    ZipReader reader;
    if (!reader.open(zipPath, error)) {
        return QStringList();
    }

    QStringList entries;
    const mz_uint count = reader.count();
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st;
        if (reader.stat(i, &st) && reader.isMediaEntry(st)) {
            entries << QString::fromUtf8(st.m_filename);
        }
    }
    entries.sort(Qt::CaseInsensitive);
    return entries;
}

QString extractEntry(const QString& zipPath, const QString& entryName, QString* error)
{
    const QString fileName = baseName(entryName);
    if (fileName.isEmpty()) {
        setError(error, QStringLiteral("Invalid entry name"));
        return QString();
    }

    const QString folder = cacheFolderFor(zipPath, entryName);
    const QString target = folder + '/' + fileName;
    if (QFileInfo::exists(target)) {
        return target;
    }

    ZipReader reader;
    if (!reader.open(zipPath, error)) {
        return QString();
    }

    const mz_uint count = reader.count();
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st;
        if (!reader.stat(i, &st) || QString::fromUtf8(st.m_filename) != entryName) {
            continue;
        }
        if (!reader.isMediaEntry(st)) {
            setError(error, QStringLiteral("Entry is not a supported Atari file"));
            return QString();
        }
        if (st.m_uncomp_size > kMaxEntrySize) {
            setError(error, QStringLiteral("Entry is too large"));
            return QString();
        }

        const QByteArray data = reader.extract(i, error);
        if (data.isEmpty()) {
            if (error && error->isEmpty()) {
                *error = QStringLiteral("Entry is empty");
            }
            return QString();
        }

        if (!QDir().mkpath(folder)) {
            setError(error, QStringLiteral("Cannot create folder %1").arg(QDir::toNativeSeparators(folder)));
            return QString();
        }
        QSaveFile out(target);
        if (!out.open(QIODevice::WriteOnly) || out.write(data) != data.size() || !out.commit()) {
            setError(error, out.errorString());
            return QString();
        }
        return target;
    }

    setError(error, QStringLiteral("Entry %1 not found in archive").arg(entryName));
    return QString();
}

}
