#pragma once

#include "library/rekordbox/onelibrarycodec.h"
#include <QFile>
#include <sqlite3.h>

namespace mixxx::rekordbox::test {

inline QByteArray exampleOneLibrary(const QString& path) {
    sqlite3* db = nullptr;
    const auto filename = QFile::encodeName(path);
    if (sqlite3_open(filename.constData(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return {};
    }
    int reserve = 80;
    const bool ok = sqlite3_exec(db, "PRAGMA page_size=4096", nullptr, nullptr, nullptr) == SQLITE_OK &&
            sqlite3_file_control(db, "main", SQLITE_FCNTL_RESERVE_BYTES, &reserve) == SQLITE_OK &&
            sqlite3_exec(db,
                    "CREATE TABLE artist(artist_id INTEGER PRIMARY KEY,name TEXT,nameForSearch TEXT);"
                    "CREATE TABLE album(album_id INTEGER PRIMARY KEY,name TEXT,nameForSearch TEXT);"
                    "CREATE TABLE genre(genre_id INTEGER PRIMARY KEY,name TEXT);"
                    "CREATE TABLE key(key_id INTEGER PRIMARY KEY,name TEXT);"
                    "CREATE TABLE content(content_id INTEGER PRIMARY KEY,title TEXT,titleForSearch TEXT,"
                    "artist_id_artist INTEGER,album_id INTEGER,genre_id INTEGER,djComment TEXT,"
                    "rating INTEGER,releaseYear INTEGER,trackNo INTEGER,path TEXT,analysisDataFilePath TEXT,"
                    "key_id INTEGER,bpmx100 INTEGER,bitrate INTEGER,length INTEGER);"
                    "CREATE TABLE playlist(playlist_id INTEGER PRIMARY KEY,playlist_id_parent INTEGER,"
                    "sequenceNo INTEGER,name TEXT,attribute INTEGER);"
                    "CREATE TABLE playlist_content(playlist_id INTEGER,content_id INTEGER,sequenceNo INTEGER);"
                    "INSERT INTO artist VALUES(1,'Shared artist','SHARED ARTIST');"
                    "INSERT INTO album VALUES(1,'Shared album','SHARED ALBUM');"
                    "INSERT INTO genre VALUES(1,'House');"
                    "INSERT INTO key VALUES(1,'Am');"
                    "INSERT INTO content VALUES(1,'First','FIRST',1,1,1,'Original',2,2020,1,"
                    "'/Contents/first.mp3','/PIONEER/first.dat',1,12000,320,180);"
                    "INSERT INTO content VALUES(2,'Second','SECOND',1,1,1,'Other',NULL,NULL,NULL,"
                    "'/Contents/second.mp3','',1,12100,320,190);"
                    "INSERT INTO playlist VALUES(1,0,0,'Set',1);"
                    "INSERT INTO playlist VALUES(2,1,0,'Opening',0);"
                    "INSERT INTO playlist_content VALUES(2,1,7),(2,2,3),(2,1,1);",
                    nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    QFile file(path);
    if (!ok || !file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QByteArray plain = file.readAll();
    return encryptOneLibrary(plain, QByteArray(4096, 1));
}

}
