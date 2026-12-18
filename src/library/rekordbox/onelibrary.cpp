#include "library/rekordbox/onelibrary.h"
#include "library/rekordbox/onelibrarycodec.h"

#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryFile>
#include <QUuid>
#include <functional>

namespace mixxx::rekordbox {
namespace {
bool withDatabase(const QByteArray& plain, bool writable,
        const std::function<bool(QSqlDatabase&)>& operation, QByteArray* updated = nullptr) {
    if (plain.isEmpty()) {
        return false;
    }
    QTemporaryFile file;
    if (!file.open() || file.write(plain) != plain.size() || !file.flush()) {
        return false;
    }
    const auto path = file.fileName();
    file.close();
    const auto connection = QUuid::createUuid().toString();
    bool ok = false;
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(path);
        if (db.open()) {
            QSqlQuery settings(db);
            ok = settings.exec(QStringLiteral("PRAGMA trusted_schema=OFF")) &&
                    settings.exec(QStringLiteral("PRAGMA journal_mode=DELETE")) &&
                    settings.exec(QStringLiteral("PRAGMA foreign_keys=ON")) &&
                    operation(db);
            settings.finish();
            if (ok && writable) {
                ok = settings.exec(QStringLiteral("PRAGMA integrity_check")) &&
                        settings.next() && settings.value(0).toString() == QStringLiteral("ok");
                settings.finish();
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(connection);
    if (ok && writable && updated) {
        QFile result(path);
        ok = result.open(QIODevice::ReadOnly);
        if (ok) {
            *updated = result.readAll();
        }
    }
    return ok;
}

QString searchText(const QString& text) {
    return text.normalized(QString::NormalizationForm_KC).toUpper();
}
}

OneLibraryContents readOneLibrary(const QByteArray& encrypted) {
    OneLibraryContents result;
    const auto plain = decryptOneLibrary(encrypted);
    result.valid = withDatabase(plain, false, [&](QSqlDatabase& db) {
        QSqlQuery query(db);
        if (!query.exec(QStringLiteral(
                    "SELECT c.content_id,c.title,coalesce(a.name,''),coalesce(b.name,''),"
                    "coalesce(g.name,''),coalesce(c.djComment,''),c.path,c.analysisDataFilePath,"
                    "coalesce(k.name,''),c.rating,c.releaseYear,c.trackNo,c.bpmx100,c.bitrate,c.length "
                    "FROM content c LEFT JOIN artist a ON a.artist_id=c.artist_id_artist "
                    "LEFT JOIN album b ON b.album_id=c.album_id "
                    "LEFT JOIN genre g ON g.genre_id=c.genre_id "
                    "LEFT JOIN key k ON k.key_id=c.key_id ORDER BY c.content_id"))) {
            return false;
        }
        while (query.next()) {
            result.tracks.push_back({query.value(0).toUInt(), query.value(1).toString(),
                    query.value(2).toString(), query.value(3).toString(), query.value(4).toString(),
                    query.value(5).toString(), query.value(6).toString(), query.value(7).toString(),
                    query.value(8).toString(), query.value(9).toInt(), query.value(10).toInt(),
                    query.value(11).toInt(), query.value(12).toInt(), query.value(13).toInt(),
                    query.value(14).toInt()});
        }
        query.finish();
        if (!query.exec(QStringLiteral(
                    "SELECT playlist_id,playlist_id_parent,sequenceNo,name,attribute FROM playlist "
                    "ORDER BY sequenceNo"))) {
            return false;
        }
        QMap<quint32, qsizetype> indexes;
        while (query.next()) {
            const auto id = query.value(0).toUInt();
            indexes.insert(id, result.playlists.size());
            result.playlists.push_back({id, query.value(1).toUInt(), query.value(2).toInt(),
                    query.value(3).toString(), query.value(4).toInt() == 1, {}});
        }
        query.finish();
        if (!query.exec(QStringLiteral(
                    "SELECT playlist_id,content_id,sequenceNo FROM playlist_content ORDER BY sequenceNo"))) {
            return false;
        }
        while (query.next()) {
            const auto it = indexes.constFind(query.value(0).toUInt());
            if (it == indexes.cend()) {
                return false;
            }
            result.playlists[*it].tracks.insert(query.value(2).toInt(), query.value(1).toUInt());
        }
        return !query.lastError().isValid();
    });
    if (!result.valid) {
        return {};
    }
    return result;
}

QByteArray editOneLibrary(const QByteArray& encrypted, quint32 id,
        const QString& field, const QVariant& previous, const QVariant& value) {
    const bool artist = field == QStringLiteral("artist");
    const bool album = field == QStringLiteral("album");
    const bool genre = field == QStringLiteral("genre");
    const bool title = field == QStringLiteral("title");
    const bool comment = field == QStringLiteral("comment");
    const bool rating = field == QStringLiteral("rating");
    const bool year = field == QStringLiteral("year");
    const bool number = field == QStringLiteral("tracknumber");
    if ((!artist && !album && !genre && !title && !comment && !rating && !year && !number) ||
            previous == value || ((artist || album || genre || title) && value.toString().trimmed().isEmpty()) ||
            value.toString().contains(QChar::Null)) {
        return {};
    }
    if (rating || year || number) {
        bool ok = false;
        const int n = value.toString().toInt(&ok);
        if (!ok || n < 0 || (rating && n > 5) || (year && n > 9999)) {
            return {};
        }
    }
    const auto plain = decryptOneLibrary(encrypted);
    QByteArray updated;
    const bool success = withDatabase(plain, true, [&](QSqlDatabase& db) {
        const QString table = artist ? QStringLiteral("artist") : album ? QStringLiteral("album") : QStringLiteral("genre");
        const QString reference = artist ? QStringLiteral("artist_id_artist") : album ? QStringLiteral("album_id") : QStringLiteral("genre_id");
        const QString column = title ? QStringLiteral("title") : comment ? QStringLiteral("djComment")
                : rating ? QStringLiteral("rating") : year ? QStringLiteral("releaseYear") : QStringLiteral("trackNo");
        QSqlQuery query(db);
        if (!db.transaction()) {
            return false;
        }
        const auto fail = [&] { db.rollback(); return false; };
        const QString select = artist || album || genre
                ? QStringLiteral("SELECT coalesce(r.name,'') FROM content c LEFT JOIN %1 r ON r.%1_id=c.%2 WHERE c.content_id=?").arg(table, reference)
                : QStringLiteral("SELECT coalesce(%1,'') FROM content WHERE content_id=?").arg(column);
        query.prepare(select);
        query.addBindValue(id);
        if (!query.exec() || !query.next() || query.value(0).toString() != previous.toString()) {
            query.finish();
            return fail();
        }
        query.finish();
        if (artist || album || genre) {
            query.prepare(QStringLiteral("SELECT %1_id FROM %1 WHERE name=?").arg(table));
            query.addBindValue(value.toString());
            if (!query.exec()) {
                return fail();
            }
            QVariant refId;
            if (query.next()) {
                refId = query.value(0);
                if (query.next()) {
                    query.finish();
                    return fail();
                }
            }
            query.finish();
            if (!refId.isValid()) {
                const auto insert = genre ? QStringLiteral("INSERT INTO genre(name) VALUES(?)")
                        : QStringLiteral("INSERT INTO %1(name,nameForSearch) VALUES(?,?)").arg(table);
                query.prepare(insert);
                query.addBindValue(value.toString());
                if (!genre) {
                    query.addBindValue(searchText(value.toString()));
                }
                if (!query.exec()) {
                    return fail();
                }
                refId = query.lastInsertId();
                query.finish();
                if (!refId.isValid()) {
                    return fail();
                }
            }
            query.prepare(QStringLiteral("UPDATE content SET %1=? WHERE content_id=?").arg(reference));
            query.addBindValue(refId);
        } else {
            query.prepare(title ? QStringLiteral("UPDATE content SET title=?,titleForSearch=? WHERE content_id=?")
                                : QStringLiteral("UPDATE content SET %1=? WHERE content_id=?").arg(column));
            query.addBindValue(value);
            if (title) {
                query.addBindValue(searchText(value.toString()));
            }
        }
        query.addBindValue(id);
        if (!query.exec() || query.numRowsAffected() != 1) {
            query.finish();
            return fail();
        }
        query.finish();
        return db.commit();
    }, &updated);
    if (!success) {
        return {};
    }
    const auto result = encryptOneLibrary(updated, encrypted);
    return !result.isEmpty() && decryptOneLibrary(result) == updated ? result : QByteArray{};
}
}
