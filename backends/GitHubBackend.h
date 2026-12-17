#pragma once

// ============================================================================
// GitHubBackend - GitHub 同步后端（REST Contents API + PAT）
// ============================================================================
// 设计取舍（参考 Obsidian Git 插件，但不引入完整 git 引擎）：
// - 把整个仓库当远端：每个 .snbx 笔记本就是仓库里的一个二进制文件，
//   用 GitHub Contents API 做 CRUD；版本历史天然由 GitHub commit 提供。
// - 不依赖 git 可执行文件 / libgit2，只依赖 Qt Core + Network，低内存。
// - 认证用个人访问令牌（PAT）：Authorization: Bearer <token>，需 repo 权限。
// - 文件的 sha 当作 etag：更新/删除必须带当前 sha（不匹配返回 409），
//   交给宿主的四选一冲突对话框处理，符合现有同步设计。
// - 全异步：QNetworkAccessManager + finished 信号，不阻塞 UI 线程。
// ============================================================================

#include "SyncBackend.h"

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QUrl>
#include <QString>

#include <functional>

namespace SyncMod {

class SyncConfig;

class GitHubBackend : public SyncBackend {
    Q_OBJECT

public:
    explicit GitHubBackend(SyncConfig* config, QObject* parent = nullptr);
    ~GitHubBackend() override;

    QString id() const override { return QStringLiteral("github"); }
    QString displayName() const override { return QStringLiteral("GitHub"); }

    void testConnection() override;
    void listRemote() override;
    void download(const RemoteEntry& entry) override;
    void upload(const QString& remotePath, const QByteArray& snbxData,
                const QString& etagToReplace = QString()) override;
    void remove(const QString& remotePath) override;

private:
    QNetworkRequest makeRequest(const QUrl& url) const;   // 统一加 Bearer 认证与请求头
    QUrl repoUrl() const;                                 // /repos/{owner}/{repo}
    QUrl contentsUrl(const QString& repoPath) const;      // /repos/{owner}/{repo}/contents/{path}?ref=branch
    QString fullPath(const QString& remotePath) const;    // 仓库内子目录(github/path) + 文件名

    // 先 GET 文件当前 sha，再回调；404 表示文件不存在（新建场景），sha 为空
    void fetchShaThen(const QString& repoPath,
                      const std::function<void(const QString& sha, int status,
                                               const QByteArray& body)>& done);

    SyncConfig* m_config = nullptr;
    QNetworkAccessManager* m_net = nullptr;
    RemoteEntry m_currentDownload;   // SyncManager 串行下载，单个缓存足够（与 WebDAV 后端一致）
};

} // namespace SyncMod
