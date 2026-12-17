#include "GitHubBackend.h"
#include "SyncConfig.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QUrlQuery>

namespace SyncMod {

namespace {

// 从 GitHub 的 JSON 错误体里取 message，拼成中文提示
QString apiError(int status, const QByteArray& body, const QString& action)
{
    QString detail;
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseErr);
    if (parseErr.error == QJsonParseError::NoError && doc.isObject())
        detail = doc.object().value(QStringLiteral("message")).toString();
    if (!detail.isEmpty())
        return QStringLiteral("%1失败：HTTP %2 %3").arg(action).arg(status).arg(detail);
    return QStringLiteral("%1失败：HTTP %2").arg(action).arg(status);
}

// 路径分段做百分号编码（中文笔记本名必须编码），保留 '/'
QString encodePath(const QString& path)
{
    return QString::fromLatin1(QUrl::toPercentEncoding(path, QByteArray("/")));
}

QString encodeSegment(const QString& segment)
{
    return QString::fromLatin1(QUrl::toPercentEncoding(segment));
}

} // namespace

GitHubBackend::GitHubBackend(SyncConfig* config, QObject* parent)
    : SyncBackend(parent)
    , m_config(config)
    , m_net(new QNetworkAccessManager(this))
{
}

GitHubBackend::~GitHubBackend() = default;

QNetworkRequest GitHubBackend::makeRequest(const QUrl& url) const
{
    QNetworkRequest req(url);
    const QString token = m_config->githubToken();
    if (!token.isEmpty())
        req.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setRawHeader("X-GitHub-Api-Version", "2022-11-28");
    req.setHeader(QNetworkRequest::UserAgentHeader, "SpeedyNote-SyncMod/1.0");
    return req;
}

QUrl GitHubBackend::repoUrl() const
{
    const QString url = QStringLiteral("https://api.github.com/repos/%1/%2")
                            .arg(encodeSegment(m_config->githubOwner()),
                                 encodeSegment(m_config->githubRepo()));
    return QUrl(url);
}

QUrl GitHubBackend::contentsUrl(const QString& repoPath) const
{
    QString path = repoPath;
    while (path.startsWith(QLatin1Char('/')))
        path.remove(0, 1);
    // fullPath("") 在配置了 github/path 时会拼出 "speedynote/" 这样的尾斜杠，
    // 列目录请求若保留尾斜杠（encodePath 会保留 '/'），GitHub Contents API 可能
    // 把它当成不存在的路径返回 404，导致空目录 / 首次同步被误判为失败。统一去掉。
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);

    QString url = repoUrl().toString() + QStringLiteral("/contents");
    if (!path.isEmpty())
        url += QLatin1Char('/') + encodePath(path);

    // ref 指定分支；默认 main，用户可在设置里改
    const QString branch = m_config->githubBranch();
    if (!branch.isEmpty()) {
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("ref"), branch);
        url += QLatin1Char('?') + query.toString(QUrl::FullyEncoded);
    }
    return QUrl(url);
}

QString GitHubBackend::fullPath(const QString& remotePath) const
{
    QString dir = m_config->githubPath();
    while (dir.endsWith(QLatin1Char('/')))
        dir.chop(1);
    while (dir.startsWith(QLatin1Char('/')))
        dir.remove(0, 1);

    QString file = remotePath;
    while (file.startsWith(QLatin1Char('/')))
        file.remove(0, 1);

    if (dir.isEmpty())
        return file;
    return dir + QLatin1Char('/') + file;
}

void GitHubBackend::testConnection()
{
    // 一次请求同时验证 token 与仓库可达：401=token 无效，403=权限不足，404=仓库不可见
    QNetworkReply* reply = m_net->get(makeRequest(repoUrl()));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        const bool ok = (status >= 200 && status < 300);

        QString msg;
        if (ok) {
            msg = QStringLiteral("连接成功：%1/%2（分支 %3）")
                      .arg(m_config->githubOwner(), m_config->githubRepo(),
                           m_config->githubBranch());
        } else if (status == 401) {
            msg = QStringLiteral("Token 无效或过期（HTTP 401），请检查 PAT 是否填写正确");
        } else if (status == 403) {
            msg = QStringLiteral("无权限访问仓库（HTTP 403），请检查 PAT 是否勾选 repo 权限");
        } else if (status == 404) {
            msg = QStringLiteral("仓库不存在或无访问权限（HTTP 404），请检查 owner / repo");
        } else {
            msg = apiError(status, body, QStringLiteral("连接"));
        }
        emit connectionTested(ok, msg);
    });
}

void GitHubBackend::listRemote()
{
    QNetworkReply* reply = m_net->get(makeRequest(contentsUrl(fullPath(QString()))));
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        if (status == 404) {
            // 全新空仓库，或 github/path 子目录还没推过任何文件：Contents API 返回 404。
            // 当成"远端暂无笔记本"处理，让 SyncManager 进入上传阶段，否则首次同步
            // 会被误判为失败，用户即使填对了 owner/repo/token 也连不上。
            // 仓库/路径本身写错的情况由 testConnection() 与后续上传报错覆盖。
            emit remoteListed({}, true, QString());
            return;
        }
        if (status < 200 || status >= 300) {
            emit remoteListed({}, false, apiError(status, body, QStringLiteral("列目录")));
            return;
        }

        QJsonParseError parseErr;
        const QJsonDocument doc = QJsonDocument::fromJson(body, &parseErr);
        if (parseErr.error != QJsonParseError::NoError || !doc.isArray()) {
            emit remoteListed({}, false, QStringLiteral("列目录失败：返回内容不是有效的文件列表"));
            return;
        }

        QList<RemoteEntry> entries;
        const QJsonArray arr = doc.array();
        for (const QJsonValue& v : arr) {
            const QJsonObject obj = v.toObject();
            const QString name = obj.value(QStringLiteral("name")).toString();
            // 目录项（type=dir）和非 .snbx 文件直接跳过
            if (!name.endsWith(QStringLiteral(".snbx"), Qt::CaseInsensitive))
                continue;

            RemoteEntry e;
            e.name = name;
            e.path = obj.value(QStringLiteral("path")).toString(name);  // 仓库内完整路径
            e.size = static_cast<qint64>(obj.value(QStringLiteral("size")).toInt());
            e.etag = obj.value(QStringLiteral("sha")).toString();       // sha 当作 etag
            // Contents API 的单文件条目没有时间戳，用当前 UTC 时间占位
            e.modified = QDateTime::currentDateTimeUtc();
            entries.append(e);
        }
        emit remoteListed(entries, true, QString());
    });
}

void GitHubBackend::download(const RemoteEntry& entry)
{
    m_currentDownload = entry;

    // 用 Accept: application/vnd.github.raw 直接拿原始字节，避免 base64 解码环节出错
    QNetworkRequest req = makeRequest(contentsUrl(entry.path.isEmpty() ? entry.name : entry.path));
    req.setRawHeader("Accept", "application/vnd.github.raw");

    QNetworkReply* reply = m_net->get(req);
    connect(reply, &QNetworkReply::downloadProgress, this,
            [this](qint64 done, qint64 total) { emit progress(done, total); });

    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        const bool ok = (status >= 200 && status < 300);
        emit downloaded(m_currentDownload, ok ? body : QByteArray(), ok,
                        ok ? QString() : apiError(status, body, QStringLiteral("下载")));
    });
}

void GitHubBackend::fetchShaThen(
    const QString& repoPath,
    const std::function<void(const QString& sha, int status, const QByteArray& body)>& done)
{
    QNetworkReply* reply = m_net->get(makeRequest(contentsUrl(repoPath)));
    connect(reply, &QNetworkReply::finished, this, [reply, done]() {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        QString sha;
        if (status >= 200 && status < 300) {
            QJsonParseError parseErr;
            const QJsonDocument doc = QJsonDocument::fromJson(body, &parseErr);
            if (parseErr.error == QJsonParseError::NoError && doc.isObject())
                sha = doc.object().value(QStringLiteral("sha")).toString();
        }
        done(sha, status, body);
    });
}

void GitHubBackend::upload(const QString& remotePath, const QByteArray& snbxData,
                           const QString& etagToReplace)
{
    const QString repoPath = fullPath(remotePath);
    const QString commitMessage = QStringLiteral("Sync SpeedyNote: %1").arg(remotePath);

    // 更新已有文件必须带当前 sha，否则 GitHub 返回 409。
    // SyncManager 调用 upload 时一般不传 etagToReplace，所以这里自己先 GET 一次。
    auto putFile = [this, repoPath, remotePath, snbxData, commitMessage](const QString& sha) {
        QJsonObject payload;
        payload.insert(QStringLiteral("message"), commitMessage);
        payload.insert(QStringLiteral("content"), QString::fromLatin1(snbxData.toBase64()));
        if (!sha.isEmpty())
            payload.insert(QStringLiteral("sha"), sha);
        const QString branch = m_config->githubBranch();
        if (!branch.isEmpty())
            payload.insert(QStringLiteral("branch"), branch);

        QNetworkRequest req = makeRequest(contentsUrl(repoPath));
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        QNetworkReply* reply = m_net->put(req, QJsonDocument(payload).toJson());

        connect(reply, &QNetworkReply::uploadProgress, this,
                [this](qint64 done, qint64 total) { emit progress(done, total); });

        connect(reply, &QNetworkReply::finished, this, [this, reply, remotePath]() {
            reply->deleteLater();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray body = reply->readAll();
            const bool ok = (status >= 200 && status < 300);

            QString newSha;
            QString msg;
            if (ok) {
                // 成功后从响应里取新 sha，供宿主记为 etag，下轮判断是否变化
                QJsonParseError parseErr;
                const QJsonDocument doc = QJsonDocument::fromJson(body, &parseErr);
                if (parseErr.error == QJsonParseError::NoError && doc.isObject()) {
                    newSha = doc.object().value(QStringLiteral("content")).toObject()
                                 .value(QStringLiteral("sha")).toString();
                }
            } else if (status == 409) {
                msg = QStringLiteral("冲突：远端文件已被他人修改（HTTP 409），请先同步拉取最新版本再重试");
            } else {
                msg = apiError(status, body, QStringLiteral("上传"));
            }
            emit uploaded(remotePath, newSha, ok, msg);
        });
    };

    if (!etagToReplace.isEmpty()) {
        putFile(etagToReplace);
        return;
    }

    fetchShaThen(repoPath, [this, putFile, remotePath](const QString& sha, int status,
                                                      const QByteArray& body) {
        if (status == 404) {
            putFile(QString());   // 文件不存在 -> 新建
            return;
        }
        if (status < 200 || status >= 300) {
            emit uploaded(remotePath, QString(), false,
                          apiError(status, body, QStringLiteral("查询远端文件")));
            return;
        }
        putFile(sha);
    });
}

void GitHubBackend::remove(const QString& remotePath)
{
    const QString repoPath = fullPath(remotePath);
    const QString commitMessage = QStringLiteral("Delete SpeedyNote: %1").arg(remotePath);

    // Contents API 的 DELETE 需要当前 sha，先 GET 一次
    fetchShaThen(repoPath, [this, repoPath, remotePath, commitMessage](
                               const QString& sha, int status, const QByteArray& body) {
        if (status == 404) {
            emit removed(remotePath, true, QStringLiteral("远端文件不存在，无需删除"));
            return;
        }
        if (status < 200 || status >= 300) {
            emit removed(remotePath, false, apiError(status, body, QStringLiteral("查询远端文件")));
            return;
        }

        QJsonObject payload;
        payload.insert(QStringLiteral("message"), commitMessage);
        payload.insert(QStringLiteral("sha"), sha);
        const QString branch = m_config->githubBranch();
        if (!branch.isEmpty())
            payload.insert(QStringLiteral("branch"), branch);

        QNetworkRequest req = makeRequest(contentsUrl(repoPath));
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        QNetworkReply* reply =
        m_net->sendCustomRequest(req, QByteArray("DELETE"), QJsonDocument(payload).toJson());

        connect(reply, &QNetworkReply::finished, this, [this, reply, remotePath]() {
            reply->deleteLater();
            const int st = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray respBody = reply->readAll();
            const bool ok = (st >= 200 && st < 300);
            emit removed(remotePath, ok,
                         ok ? QString() : apiError(st, respBody, QStringLiteral("删除")));
        });
    });
}

} // namespace SyncMod
