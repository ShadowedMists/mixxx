#pragma once

#include <QByteArray>

namespace mixxx::rekordbox {

QByteArray decryptOneLibrary(const QByteArray& encrypted);
QByteArray encryptOneLibrary(const QByteArray& sqlite, const QByteArray& original);

}
