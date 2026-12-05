/**********************************************************************
 *
 **********************************************************************
 * Copyright (C) 2023-2026 MX Authors
 *
 * Authors: Adrian <adrian@mxlinux.org>
 *          MX Linux <http://mxlinux.org>
 *
 * This is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this package. If not, see <http://www.gnu.org/licenses/>.
 **********************************************************************/
#include "singleinstance.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QSettings>
#include <QTimer>
#include <QUrl>

#include <memory>

#include <sys/stat.h>
#include <unistd.h>

namespace
{
constexpr int connectTimeoutMs {1000};
// Longer, since the running instance answers from its GUI thread.
constexpr int ackTimeoutMs {3000};
constexpr char ack[] {"ok\n"};
constexpr qint64 maxRequestSize {64 * 1024}; // Encoded bytes, including the terminating newline.
constexpr int requestTimeoutMs {5000};

// All displays use the same settings file. Only one plain browser may restore or replace SavedTabs.
std::unique_ptr<QLockFile> sessionLock;

void claimSavedSession()
{
    if (sessionLock) {
        return;
    }
    const QFileInfo settingsFile(QSettings().fileName());
    if (!QDir().mkpath(settingsFile.absolutePath())) {
        return;
    }
    auto candidate = std::make_unique<QLockFile>(settingsFile.filePath() + ".session.lock");
    candidate->setStaleLockTime(0);
    if (candidate->tryLock()) {
        sessionLock = std::move(candidate);
        // Older versions saved credentials with the address, even for sessions no longer restored.
        QSettings settings;
        const int count = settings.beginReadArray("SavedTabs");
        for (int i = 0; i < count; ++i) {
            settings.setArrayIndex(i);
            const QUrl url(settings.value("url").toString());
            if (!url.userInfo().isEmpty()) {
                settings.setValue("url", url.toString(QUrl::RemoveUserInfo));
            }
        }
        settings.endArray();
    }
}

// One running browser per display, so a link opened in a second graphical session of the same user
// stays in that session.
QString socketName()
{
    QString display = qEnvironmentVariable("WAYLAND_DISPLAY");
    if (display.isEmpty()) {
        display = qEnvironmentVariable("DISPLAY");
        // ":0" and ":0.0" name the same display.
        const qsizetype colon = display.lastIndexOf(QLatin1Char(':'));
        const qsizetype dot = colon < 0 ? -1 : display.indexOf(QLatin1Char('.'), colon);
        if (dot > colon) {
            display.truncate(dot);
        }
    }
    // A hash keeps distinct names apart ("wayland.0" and "wayland_0") and the path within sun_path.
    const QByteArray hash = QCryptographicHash::hash(display.toUtf8(), QCryptographicHash::Sha256).toHex().left(16);
    return QStringLiteral("mx-viewer-%1.sock").arg(QString::fromLatin1(hash));
}

// The socket goes only in a private runtime directory owned by this user (as XDG requires, mode 0700),
// never in a shared place like /tmp where another user could create it first. Empty means
// single-instance mode is off.
QString socketPath()
{
    QStringList candidates;
    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (!runtimeDir.isEmpty()) {
        candidates << runtimeDir;
    }
    candidates << QStringLiteral("/run/user/%1").arg(getuid());
    for (const QString &dir : std::as_const(candidates)) {
        struct stat info {};
        if (stat(QFile::encodeName(dir).constData(), &info) == 0 && S_ISDIR(info.st_mode)
            && info.st_uid == getuid() && (info.st_mode & 077) == 0) {
            return QDir(dir).filePath(socketName());
        }
    }
    return {};
}

void readRequest(QLocalSocket *socket, bool newWindow, const std::function<void(const SingleInstance::Request &)> &handler)
{
    if (socket->state() != QLocalSocket::ConnectedState) {
        return;
    }
    if (!socket->canReadLine()) {
        if (socket->bytesAvailable() >= maxRequestSize) {
            socket->abort();
        }
        return;
    }
    // One request per connection.
    // readLine reserves one byte of its limit for a trailing NUL.
    const QByteArray line = socket->readLine(maxRequestSize + 1);
    if (!line.endsWith('\n')) {
        socket->abort();
        return;
    }
    SingleInstance::Request request;
    if (newWindow) {
        const QJsonArray fields = QJsonDocument::fromJson(line).array();
        if (fields.size() != 3 || !fields[0].isString() || !fields[1].isString() || !fields[2].isBool()) {
            socket->abort();
            return;
        }
        request = {fields[0].toString(), fields[1].toString(), true, fields[2].toBool()};
    } else {
        request.argument = QString::fromUtf8(line).trimmed();
        claimSavedSession();
    }
    // Tell the sender the request was taken, so it can exit; disconnecting flushes this first.
    socket->write(ack);
    socket->disconnectFromServer();
    handler(request);
}
} // namespace

bool SingleInstance::canForwardUrl(const QUrl &url)
{
    static const QStringList schemes {"http", "https", "file", "ftp"};
    return url.isEmpty() || schemes.contains(url.scheme());
}

bool SingleInstance::forward(Request request)
{
    const QString path = socketPath();
    if (path.isEmpty()) {
        return false;
    }
    // The running instance has a different working directory, so send local paths (files or
    // directories, as displaySite() accepts) as absolute URLs.
    const QFileInfo file(request.argument);
    if (!request.argument.isEmpty() && file.exists()) {
        request.argument = QUrl::fromLocalFile(file.absoluteFilePath()).toString(QUrl::FullyEncoded);
    }
    // A standalone viewer can open internal or other schemes that IPC deliberately excludes.
    if (request.newWindow && !canForwardUrl(QUrl::fromUserInput(request.argument))) {
        return false;
    }
    QByteArray payload;
    if (request.newWindow) {
        const QJsonArray fields {request.argument, request.title, request.fullScreen};
        payload = QJsonDocument(fields).toJson(QJsonDocument::Compact);
    } else {
        payload = request.argument.toUtf8();
        if (payload.contains('\n')) {
            return false;
        }
    }
    payload.append('\n');
    if (payload.size() > maxRequestSize) {
        return false;
    }
    QLocalSocket socket;
    socket.connectToServer(request.newWindow ? path + ".window" : path);
    if (!socket.waitForConnected(connectTimeoutMs) || socket.write(payload) != payload.size()
        || !socket.waitForBytesWritten(connectTimeoutMs)) {
        return false;
    }
    // A connection can succeed through the listen backlog even if the instance is hung, so only its
    // answer counts as delivered.
    while (!socket.canReadLine()) {
        if (!socket.waitForReadyRead(ackTimeoutMs)) {
            return false;
        }
    }
    return socket.readLine() == ack;
}

bool SingleInstance::ownsSavedSession()
{
    return sessionLock != nullptr;
}

bool SingleInstance::listen(QObject *parent, bool plainLaunch, const std::function<void(const SingleInstance::Request &)> &handler)
{
    const QString path = socketPath();
    if (path.isEmpty()) {
        // Forwarding is unavailable, but a plain launch can still own the saved session.
        if (plainLaunch) {
            claimSavedSession();
        }
        return true;
    }
    // With UserAccessOption, listen() renames its socket over an existing one, so it would silently take
    // the path from a live instance that was just slow to answer. The lock decides who serves; it is
    // held until exit; a lock left by a dead process is detected by its PID and taken over.
    static std::unique_ptr<QLockFile> lock;
    if (lock) {
        return false;
    }
    auto candidate = std::make_unique<QLockFile>(path + QStringLiteral(".lock"));
    candidate->setStaleLockTime(0);
    if (!candidate->tryLock(0)) {
        return false;
    }
    lock = std::move(candidate);
    // Keep the original URL-only endpoint for compatible launches across upgrades.
    const auto startServer = [parent, &handler](const QString &endpoint, bool newWindow) -> QLocalServer * {
        QLocalServer::removeServer(endpoint);
        auto *server = new QLocalServer(parent);
        server->setSocketOptions(QLocalServer::UserAccessOption);
        if (!server->listen(endpoint)) {
            delete server;
            return nullptr;
        }
        QObject::connect(server, &QLocalServer::newConnection, server, [server, newWindow, handler] {
            while (QLocalSocket *socket = server->nextPendingConnection()) {
                socket->setReadBufferSize(maxRequestSize);
                QObject::connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
                // A client that connects and never finishes its request would otherwise stay open forever.
                QTimer::singleShot(requestTimeoutMs, socket, [socket] {
                    socket->abort();
                    socket->deleteLater();
                });
                QObject::connect(socket, &QLocalSocket::readyRead, socket, [socket, newWindow, handler] { readRequest(socket, newWindow, handler); });
                readRequest(socket, newWindow, handler);
            }
        });
        return server;
    };
    auto *plainServer = startServer(path, false);
    if (!plainServer || !startServer(path + ".window", true)) {
        delete plainServer;
        lock.reset();
        return false;
    }
    if (plainLaunch) {
        claimSavedSession();
    }
    return true;
}
