#pragma once

#include <QByteArray>
#include <QMap>
#include <QString>
#include <QVariant>
#include <QVector>

namespace mixxx::rekordbox {

struct OneLibraryTrack {
    quint32 id;
    QString title;
    QString artist;
    QString album;
    QString genre;
    QString comment;
    QString path;
    QString analysisPath;
    QString key;
    int rating;
    int year;
    int trackNumber;
    int bpm100;
    int bitrate;
    int durationSeconds;
};

struct OneLibraryPlaylist {
    quint32 id;
    quint32 parent;
    int sequence;
    QString name;
    bool folder;
    QMap<int, quint32> tracks;
};

struct OneLibraryContents {
    QVector<OneLibraryTrack> tracks;
    QVector<OneLibraryPlaylist> playlists;
    bool valid = false;
};

OneLibraryContents readOneLibrary(const QByteArray& encrypted);
QByteArray editOneLibrary(const QByteArray& encrypted, quint32 id,
        const QString& field, const QVariant& previous, const QVariant& value,
        const QString& previousPath = {}, const QString& newPath = {});
QByteArray renameOneLibraryPlaylist(const QByteArray& encrypted, quint32 id,
        const QString& previous, const QString& name);
QByteArray createOneLibraryPlaylist(const QByteArray& encrypted, quint32 parent,
        const QString& name);
QByteArray setOneLibraryPlaylistTracks(const QByteArray& encrypted, quint32 id,
        const QMap<int, quint32>& previous, const QVector<quint32>& orderedIds);
QByteArray moveOneLibraryPlaylist(const QByteArray& encrypted, const OneLibraryPlaylist& previous,
        quint32 parent, int row);
QByteArray removeOneLibraryPlaylist(const QByteArray& encrypted, const OneLibraryPlaylist& previous);

}
