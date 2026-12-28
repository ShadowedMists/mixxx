#pragma once

#include <QByteArray>
#include <QMap>
#include <QString>
#include <QStringList>
#include <functional>

class QWidget;
class QSqlDatabase;

namespace mixxx::rekordbox {
struct CommentRow {
    QString title;
    QString comment;
    qsizetype offset = -1;
    qsizetype rowOffset = -1;
    bool operator==(const CommentRow&) const = default;
};
using CommentRows = QMap<quint32, CommentRow>;
CommentRows readComments(const QByteArray& data);
QByteArray editComment(const QByteArray& data, quint32 id, const QString& value, bool enabled);
QByteArray editRating(const QByteArray& data, quint32 id, int previous, int value, bool enabled);
QByteArray editYear(const QByteArray& data, quint32 id, int previous, int value, bool enabled);
QByteArray editTrackNumber(const QByteArray& data, quint32 id, int previous, int value, bool enabled);
QByteArray editTitle(const QByteArray& data, quint32 id, const QString& value, bool enabled);
QString legacyMediaPath(const QByteArray& data, quint32 id);
QByteArray editLegacyMediaPath(const QByteArray& data, quint32 id,
        const QString& previous, const QString& value);
enum class ReferenceField { Artist, Genre, Album };
struct OneLibraryContents;
struct LegacyReferenceRepair {
    bool valid = false;
    QByteArray repaired;
    QStringList changes;
};
LegacyReferenceRepair repairLegacyReferences(const QByteArray& legacy,
        const OneLibraryContents& contents);
QByteArray editReference(const QByteArray& data,
        quint32 id,
        ReferenceField field,
        const QString& previous,
        const QString& value,
        bool enabled);
struct WriteTarget {
    QString path;
    std::function<bool()> matchesDevice;
    std::function<bool()> readyToWrite = {};
    bool useSelectedDevice = false;
    bool moveMedia = false;
};
WriteTarget configuredWriteTarget(bool allowSelectedDevice = false);
WriteTarget playlistWriteTarget(const QString& path, bool enabled);
struct LegacyReview {
    QByteArray original;
    QByteArray library;
    LegacyReferenceRepair plan;
};
LegacyReview prepareLegacyReview(const WriteTarget& target);
bool saveLegacyReview(const WriteTarget& target, const LegacyReview& review,
        const QString& directory, QString* error);
bool savePlaylistChanges(const WriteTarget& target, const QByteArray& original,
        const QByteArray& edited, const QString& settingsDirectory, QString* error);
QString saveInlineComment(const QSqlDatabase& database,
        int localId,
        const QString& previous,
        const QString& value,
        const QString& directory,
        bool enabled,
        const WriteTarget& target = {},
        QString* error = nullptr);
QString saveInlineRating(const QSqlDatabase& database,
        int localId,
        int previous,
        int value,
        const QString& directory,
        bool enabled,
        const WriteTarget& target = {},
        QString* error = nullptr);
QString saveInlineYear(const QSqlDatabase& database,
        int localId,
        int previous,
        int value,
        const QString& directory,
        bool enabled,
        const WriteTarget& target = {},
        QString* error = nullptr);
QString saveInlineTrackNumber(const QSqlDatabase& database,
        int localId,
        int previous,
        int value,
        const QString& directory,
        bool enabled,
        const WriteTarget& target = {},
        QString* error = nullptr);
QString saveInlineReference(const QSqlDatabase& database,
        int localId,
        ReferenceField field,
        const QString& previous,
        const QString& value,
        const QString& directory,
        bool enabled,
        const WriteTarget& target = {},
        QString* error = nullptr);
QString saveInlineTitle(const QSqlDatabase& database,
        int localId,
        const QString& previous,
        const QString& value,
        const QString& directory,
        bool enabled,
        const WriteTarget& target = {},
        QString* error = nullptr);
void openCommentLab(QWidget* parent, const QString& path, bool enabled);
}
