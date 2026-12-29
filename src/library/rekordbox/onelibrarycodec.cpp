#include "library/rekordbox/onelibrarycodec.h"
#include "library/rekordbox/timing.h"

#include <algorithm>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <QtEndian>

namespace mixxx::rekordbox {
namespace {
constexpr int kPageSize = 4096;
constexpr int kReserved = 80;

QByteArray passphrase() {
    const QByteArray alphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!#$%&()*+-;<=>?@^_`{|}~";
    const QByteArray blob = "PN_1dH8$oLJY)16j_RvM6qphWw`476>;C1cWmI#se(PG`j}~xAjlufj?`#0i{;=glh(SkW)y0>n?YEiD`l%t(";
    const QByteArray mask = "657f48f84c437cc1";
    QByteArray compressed(4, 0);
    qToBigEndian<quint32>(1024, compressed.data());
    int decoded = 0;
    for (qsizetype i = 0; i < blob.size(); i += 5) {
        const auto count = std::min<qsizetype>(5, blob.size() - i);
        quint64 value = 0;
        for (int j = 0; j < 5; ++j) {
            const auto digit = alphabet.indexOf(j < count ? blob.at(i + j) : '~');
            if (digit < 0) {
                return {};
            }
            value = value * 85 + digit;
        }
        char bytes[4];
        qToBigEndian<quint32>(quint32(value), bytes);
        for (int j = 0; j < count - 1; ++j) {
            compressed.append(char(quint8(bytes[j]) ^ quint8(mask.at(decoded++ % mask.size()))));
        }
    }
    return qUncompress(compressed);
}

struct Keys {
    QByteArray encryption;
    QByteArray authentication;
};

Keys derive(const QByteArray& salt) {
    if (salt.size() != 16) {
        return {};
    }
    const auto password = passphrase();
    if (password.isEmpty()) {
        return {};
    }
    Keys keys{QByteArray(32, 0), QByteArray(32, 0)};
    if (!PKCS5_PBKDF2_HMAC(password.constData(), int(password.size()),
                reinterpret_cast<const unsigned char*>(salt.constData()), 16, 256000,
                EVP_sha512(), 32, reinterpret_cast<unsigned char*>(keys.encryption.data()))) {
        return {};
    }
    auto macSalt = salt;
    for (auto& byte : macSalt) {
        byte = char(quint8(byte) ^ 0x3a);
    }
    if (!PKCS5_PBKDF2_HMAC(keys.encryption.constData(), 32,
                reinterpret_cast<const unsigned char*>(macSalt.constData()), 16, 2,
                EVP_sha512(), 32, reinterpret_cast<unsigned char*>(keys.authentication.data()))) {
        return {};
    }
    return keys;
}

QByteArray authenticate(const QByteArray& key, const QByteArray& page, int number) {
    char pageNumber[4];
    qToLittleEndian<quint32>(quint32(number), pageNumber);
    QByteArray input = page;
    input.append(pageNumber, 4);
    QByteArray result(64, 0);
    unsigned int size = 0;
    if (!HMAC(EVP_sha512(), key.constData(), int(key.size()),
                reinterpret_cast<const unsigned char*>(input.constData()), size_t(input.size()),
                reinterpret_cast<unsigned char*>(result.data()), &size) || size != 64) {
        return {};
    }
    return result;
}

QByteArray transform(const QByteArray& input, const QByteArray& key,
        const QByteArray& iv, bool encrypt) {
    auto* context = EVP_CIPHER_CTX_new();
    if (!context) {
        return {};
    }
    QByteArray output(input.size() + 16, 0);
    int written = 0;
    int final = 0;
    const bool ok = EVP_CipherInit_ex(context, EVP_aes_256_cbc(), nullptr,
                            reinterpret_cast<const unsigned char*>(key.constData()),
                            reinterpret_cast<const unsigned char*>(iv.constData()), encrypt) == 1 &&
            EVP_CIPHER_CTX_set_padding(context, 0) == 1 &&
            EVP_CipherUpdate(context, reinterpret_cast<unsigned char*>(output.data()), &written,
                    reinterpret_cast<const unsigned char*>(input.constData()), int(input.size())) == 1 &&
            EVP_CipherFinal_ex(context, reinterpret_cast<unsigned char*>(output.data()) + written, &final) == 1;
    EVP_CIPHER_CTX_free(context);
    if (!ok || written + final != input.size()) {
        return {};
    }
    output.resize(written + final);
    return output;
}

bool validSize(const QByteArray& data) {
    return data.size() >= kPageSize && data.size() % kPageSize == 0 &&
            data.size() <= 256 * 1024 * 1024;
}
}

QByteArray decryptOneLibrary(const QByteArray& encrypted) {
    const ScopedTiming timing("decrypt");
    if (!validSize(encrypted)) {
        return {};
    }
    const auto keys = derive(encrypted.left(16));
    if (keys.encryption.isEmpty()) {
        return {};
    }
    QByteArray result(encrypted.size(), 0);
    for (qsizetype page = 0; page < encrypted.size(); page += kPageSize) {
        const auto start = page + (page == 0 ? 16 : 0);
        const auto end = page + kPageSize - kReserved;
        const auto iv = encrypted.mid(end, 16);
        const auto signature = authenticate(keys.authentication, encrypted.mid(start, end + 16 - start),
                int(page / kPageSize + 1));
        if (signature.size() != 64 ||
                CRYPTO_memcmp(signature.constData(), encrypted.constData() + end + 16, 64) != 0) {
            return {};
        }
        const auto plain = transform(encrypted.mid(start, end - start), keys.encryption, iv, false);
        if (plain.size() != end - start) {
            return {};
        }
        result.replace(start, plain.size(), plain);
    }
    result.replace(0, 16, QByteArray("SQLite format 3\0", 16));
    if (qFromBigEndian<quint16>(result.constData() + 16) != kPageSize ||
            quint8(result.at(20)) != kReserved) {
        return {};
    }
    return result;
}

QByteArray encryptOneLibrary(const QByteArray& sqlite, const QByteArray& original) {
    const ScopedTiming timing("encrypt");
    if (!validSize(sqlite) || !validSize(original) ||
            !sqlite.startsWith(QByteArray("SQLite format 3\0", 16)) ||
            qFromBigEndian<quint16>(sqlite.constData() + 16) != kPageSize ||
            quint8(sqlite.at(20)) != kReserved) {
        return {};
    }
    const auto salt = original.left(16);
    const auto keys = derive(salt);
    if (keys.encryption.isEmpty()) {
        return {};
    }
    QByteArray result(sqlite.size(), 0);
    result.replace(0, 16, salt);
    for (qsizetype page = 0; page < sqlite.size(); page += kPageSize) {
        const auto start = page + (page == 0 ? 16 : 0);
        const auto end = page + kPageSize - kReserved;
        QByteArray iv(16, 0);
        if (RAND_bytes(reinterpret_cast<unsigned char*>(iv.data()), 16) != 1) {
            return {};
        }
        const auto cipher = transform(sqlite.mid(start, end - start), keys.encryption, iv, true);
        if (cipher.size() != end - start) {
            return {};
        }
        const auto signature = authenticate(keys.authentication, cipher + iv, int(page / kPageSize + 1));
        if (signature.size() != 64) {
            return {};
        }
        result.replace(start, cipher.size(), cipher);
        const QByteArray reserved = iv + signature;
        result.replace(end, 80, reserved);
    }
    return result;
}
}
