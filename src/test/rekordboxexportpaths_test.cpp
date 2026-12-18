#include "library/rekordbox/exportpaths.h"

#include <gtest/gtest.h>

#include <QFile>
#include <QTemporaryDir>

namespace {

TEST(RekordboxExportPaths, DetectsFormatsIndependently) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const QDir root(temp.path());
    const auto folder = QStringLiteral("PIONEER/rekordbox/");
    ASSERT_TRUE(root.mkpath(folder));
    const auto legacy = root.filePath(folder + QStringLiteral("export.pdb"));
    const auto modern = root.filePath(folder + QStringLiteral("exportLibrary.db"));
    const auto empty = mixxx::rekordbox::findExportPaths(root);
    EXPECT_TRUE(empty.legacy.isEmpty());
    EXPECT_TRUE(empty.oneLibrary.isEmpty());
    ASSERT_TRUE(QFile(modern).open(QIODevice::WriteOnly));
    const auto oneOnly = mixxx::rekordbox::findExportPaths(root);
    EXPECT_TRUE(oneOnly.legacy.isEmpty());
    EXPECT_EQ(modern, oneOnly.oneLibrary);
    ASSERT_TRUE(QFile(legacy).open(QIODevice::WriteOnly));
    const auto dual = mixxx::rekordbox::findExportPaths(root);
    EXPECT_EQ(legacy, dual.legacy);
    EXPECT_EQ(modern, dual.oneLibrary);
}

TEST(RekordboxExportPaths, IgnoresDirectoriesAndFindsHiddenLegacyExport) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const QDir root(temp.path());
    ASSERT_TRUE(root.mkpath(QStringLiteral("PIONEER/rekordbox/export.pdb")));
    ASSERT_TRUE(root.mkpath(QStringLiteral("PIONEER/rekordbox/exportLibrary.db")));
    ASSERT_TRUE(root.mkpath(QStringLiteral(".PIONEER/rekordbox")));
    const auto path = root.filePath(QStringLiteral(".PIONEER/rekordbox/export.pdb"));
    ASSERT_TRUE(QFile(path).open(QIODevice::WriteOnly));
    const auto paths = mixxx::rekordbox::findExportPaths(root);
    EXPECT_EQ(path, paths.legacy);
    EXPECT_TRUE(paths.oneLibrary.isEmpty());
}

}
