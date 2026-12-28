#pragma once

#include "library/rekordbox/exportpaths.h"

#include <QRegularExpression>
#include <QStringList>

namespace mixxx::rekordbox {

inline QString mediaFolderName(QString name, bool artist) {
    name = name.trimmed();
    if (name.isEmpty()) {
        return artist ? QStringLiteral("UnknownArtist") : QStringLiteral("UnknownAlbum");
    }
    name.replace(QRegularExpression(QStringLiteral("[<>:\"/\\\\|?*\\x00-\\x1f]")), QStringLiteral("_"));
    while (name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' '))) {
        name.chop(1);
    }
    static const QRegularExpression reserved(
            QStringLiteral("^(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])(?:\\.|$)"),
            QRegularExpression::CaseInsensitiveOption);
    if (reserved.match(name).hasMatch()) {
        name.prepend(QLatin1Char('_'));
    }
    return name;
}

inline QString renamedMediaPath(const QString& path, bool artist,
        const QString& previous, const QString& value) {
    const auto normalized = QDir::fromNativeSeparators(path);
    const bool leadingSlash = normalized.startsWith(QLatin1Char('/'));
    const auto parts = (leadingSlash ? normalized.mid(1) : normalized).split(QLatin1Char('/'));
    if (parts.size() != 4 || parts[0].compare(QStringLiteral("Contents"), Qt::CaseInsensitive) != 0 ||
            resolveOneLibraryPath(QDir(), path).isEmpty() ||
            parts[3].isEmpty() || parts[3] == QStringLiteral(".") ||
            parts[3] == QStringLiteral("..") || value.contains(QChar::Null)) {
        return {};
    }
    const int index = artist ? 1 : 2;
    if (parts[index].compare(mediaFolderName(previous, artist), Qt::CaseInsensitive) != 0) {
        return {};
    }
    auto renamed = parts;
    renamed[index] = mediaFolderName(value, artist);
    if (renamed[index].isEmpty() || renamed[index] == parts[index]) {
        return {};
    }
    return (leadingSlash ? QStringLiteral("/") : QString()) + renamed.join(QLatin1Char('/'));
}

inline bool isDeviceMediaPath(const QDir& root, const QString& path) {
    const auto full = resolveOneLibraryPath(root, path);
    const auto canonicalRoot = QFileInfo(root.absolutePath()).canonicalFilePath();
    if (full.isEmpty() || canonicalRoot.isEmpty()) {
        return false;
    }
    QFileInfo current(full);
    while (!current.exists()) {
        if (current.isSymLink()) {
            return false;
        }
        const auto parent = current.dir().absolutePath();
        if (parent == current.absoluteFilePath() || parent.isEmpty()) {
            return false;
        }
        current.setFile(parent);
    }
    const auto actual = QDir::fromNativeSeparators(current.canonicalFilePath());
    const auto expected = QDir::cleanPath(current.absoluteFilePath());
    const auto rootPrefix = canonicalRoot.endsWith(QLatin1Char('/'))
            ? canonicalRoot
            : canonicalRoot + QLatin1Char('/');
    return actual.compare(expected, Qt::CaseInsensitive) == 0 &&
            (actual.compare(canonicalRoot, Qt::CaseInsensitive) == 0 ||
                    actual.startsWith(rootPrefix, Qt::CaseInsensitive));
}

}
