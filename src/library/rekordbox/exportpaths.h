#pragma once

#include <QDir>
#include <QFileInfo>
#include <QString>

namespace mixxx::rekordbox {

inline bool hasOneLibrarySidecars(const QString& path) {
    return QFileInfo::exists(path + QStringLiteral("-wal")) ||
            QFileInfo::exists(path + QStringLiteral("-shm")) ||
            QFileInfo::exists(path + QStringLiteral("-journal"));
}

inline QString resolveOneLibraryPath(const QDir& device, const QString& path) {
    auto relative = QDir::fromNativeSeparators(path);
    if (relative.startsWith(QLatin1Char('/'))) {
        relative.remove(0, 1);
    }
    relative = QDir::cleanPath(relative);
    if (relative.isEmpty() || relative == QStringLiteral(".") ||
            relative == QStringLiteral("..") || relative.startsWith(QStringLiteral("../")) ||
            relative.contains(QChar::Null) || !QDir::isRelativePath(relative)) {
        return {};
    }
#ifdef Q_OS_WIN
    if (relative.contains(QLatin1Char(':'))) {
        return {};
    }
#endif
    return device.filePath(relative);
}

struct ExportPaths {
    QString legacy;
    QString oneLibrary;
};

inline ExportPaths findExportPaths(const QDir& device) {
    ExportPaths paths;
    for (const auto& folder : {QStringLiteral("PIONEER/rekordbox/"),
                 QStringLiteral(".PIONEER/rekordbox/")}) {
        const auto legacy = device.filePath(folder + QStringLiteral("export.pdb"));
        if (paths.legacy.isEmpty() && QFileInfo(legacy).isFile()) {
            paths.legacy = legacy;
        }
        const auto oneLibrary = device.filePath(folder + QStringLiteral("exportLibrary.db"));
        if (paths.oneLibrary.isEmpty() && QFileInfo(oneLibrary).isFile()) {
            paths.oneLibrary = oneLibrary;
        }
    }
    return paths;
}

}
