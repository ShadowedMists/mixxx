#pragma once

#include <QDir>
#include <QFileInfo>
#include <QString>

namespace mixxx::rekordbox {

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
