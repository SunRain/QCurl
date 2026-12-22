#include "QCNetworkAccessManager.h"
#include "QCNetworkDownloadToDeviceJob.h"
#include "QCNetworkError.h"
#include "QCNetworkMultipartBody.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "QCNetworkResumableDownloadJob.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

using namespace QCurl;

class FileTransferDemo : public QObject
{
    Q_OBJECT

public:
    explicit FileTransferDemo(QObject *parent = nullptr)
        : QObject(parent)
    {
        m_streamFilePath    = QDir::temp().filePath("qcurl_stream_download.bin");
        m_resumableFilePath = QDir::temp().filePath("qcurl_resumable_download.bin");
    }

    /// 依次演示流式下载、上传和中断后续传，任一阶段失败均以非零退出。
    void start()
    {
        qDebug() << "========================================";
        qDebug() << "FileTransferDemo - 流式/断点续传示例";
        qDebug() << "httpbin 服务:" << baseUrl();
        qDebug() << "========================================";
        runStreamingDownload();
    }

private:
    QString baseUrl() const
    {
        const QString env = qEnvironmentVariable("QCURL_HTTPBIN_BASE");
        return env.isEmpty() ? QStringLiteral("http://localhost:8935") : env;
    }

    void runStreamingDownload()
    {
        QFile *file = new QFile(m_streamFilePath, this);
        if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            qWarning() << "无法打开文件用于写入:" << m_streamFilePath;
            return finishDemo(1);
        }

        QUrl url(baseUrl() + "/stream-bytes/65536?seed=42&chunk_size=4096");
        qDebug() << "[1/3] 开始流式下载:" << url.toString();

        auto *job = new QCNetworkDownloadToDeviceJob(&m_manager, url, file, this);
        connect(job, &QCNetworkTransferJob::progress, this, [](qint64 received, qint64 total) {
            if (total > 0) {
                qDebug() << "  -> 下载进度" << received << "/" << total;
            }
        });

        connect(job, &QCNetworkTransferJob::finished, this, [this, file, job]() {
            file->close();
            if (job->error() == NetworkError::NoError) {
                qDebug() << "  ✓ 流式下载完成，文件位于" << m_streamFilePath;
                runStreamingUpload();
            } else {
                qWarning() << "  ✗ 流式下载失败:" << job->errorString();
                finishDemo(1);
            }
            if (auto *reply = job->reply()) {
                reply->deleteLater();
            }
            job->deleteLater();
            file->deleteLater();
        });
        job->start();
    }

    void runStreamingUpload()
    {
        QFile *file = new QFile(m_streamFilePath, this);
        if (!file->open(QIODevice::ReadOnly)) {
            qWarning() << "无法读取流式下载后的文件" << m_streamFilePath;
            return finishDemo(1);
        }

        QUrl url(baseUrl() + "/post");
        qDebug() << "[2/3] 从文件流式上传:" << url.toString();

        QString bodyError;
        auto body = QCNetworkMultipartBody::fromSingleFileDevice(file,
                                                                 QStringLiteral("file"),
                                                                 QFileInfo(*file).fileName(),
                                                                 QStringLiteral(
                                                                     "application/octet-stream"),
                                                                 file->size(),
                                                                 &bodyError);
        if (!body.has_value()) {
            qWarning() << "无法创建 multipart body:" << bodyError;
            file->deleteLater();
            return finishDemo(1);
        }

        QCNetworkRequest request(url);
        request.setRawHeader(QByteArrayLiteral("Content-Type"), body->contentType());
        QString takeError;
        auto *bodyDevice = body->takeDevice(nullptr, &takeError);
        if (!bodyDevice) {
            qWarning() << "无法取得 multipart 流式设备:" << takeError;
            file->deleteLater();
            return finishDemo(1);
        }
        auto *reply = m_manager.post(request, bodyDevice, body->sizeBytes());
        if (!reply) {
            qWarning() << "无法创建上传请求";
            bodyDevice->deleteLater();
            file->deleteLater();
            return finishDemo(1);
        }
        bodyDevice->setParent(reply);
        observeUpload(reply, file);
    }

    void observeUpload(QCNetworkReply *reply, QFile *file)
    {
        connect(reply, &QCNetworkReply::uploadProgress, this, [](qint64 sent, qint64 total) {
            if (total > 0) {
                qDebug() << "  -> 上传进度" << sent << "/" << total;
            }
        });

        connect(reply, &QCNetworkReply::finished, this, [this, reply, file]() {
            if (reply->error() == NetworkError::NoError) {
                auto data = reply->readAll();
                if (data.has_value()) {
                    QJsonDocument doc = QJsonDocument::fromJson(data.value());
                    qDebug() << "  ✓ 上传成功，httpbin 回显大小"
                             << doc["files"].toObject()["file"].toString().toUtf8().size()
                             << "字节";
                }
                runResumableDownload();
            } else {
                qWarning() << "  ✗ 流式上传失败:" << reply->errorString();
                finishDemo(1);
            }
            reply->deleteLater();
            file->close();
            file->deleteLater();
        });
    }

    // httpbin 的 /range 上限为 100 KiB，分块延时使本机也能观察到未完成的前缀。
    static constexpr int kTotalBytes = 96 * 1024;

    void runResumableDownload()
    {
        if (QFileInfo::exists(m_resumableFilePath)) {
            qWarning() << "演示需要空的临时目录，已有文件：" << m_resumableFilePath;
            return finishDemo(1);
        }
        qDebug() << "[3/3] 断点续传演示:" << m_resumableFilePath;
        startResumableAttempt(0);
    }

    void startResumableAttempt(qint64 offset)
    {
        const QUrl url(baseUrl()
                       + QStringLiteral("/range/%1?duration=1&chunk_size=4096").arg(kTotalBytes));
        auto *job = new QCNetworkResumableDownloadJob(&m_manager,
                                                      url,
                                                      m_resumableFilePath,
                                                      false,
                                                      this);
        if (offset == 0) {
            connect(job, &QCNetworkTransferJob::progress, this, [this, job](qint64 received, qint64) {
                auto *reply = job->reply();
                if (!m_cancelledOnce && received >= kTotalBytes / 3 && received < kTotalBytes
                    && reply && reply->httpStatusCode() == 200) {
                    m_cancelledOnce = true;
                    qDebug() << "模拟网络中断，主动取消";
                    reply->cancel();
                }
            });
        }
        connect(job, &QCNetworkTransferJob::finished, this, [this, job, offset] {
            if (auto *reply = job->reply()) {
                reply->deleteLater();
            }
            job->deleteLater();
            if (offset == 0) {
                resumeAfterCancellation(*job);
            } else {
                checkResumedDownload(*job, offset);
            }
        });
        job->start();
    }

    void resumeAfterCancellation(const QCNetworkResumableDownloadJob &job)
    {
        const auto *reply = job.reply();
        if (!m_cancelledOnce || job.error() != NetworkError::OperationCancelled || !reply
            || reply->error() != NetworkError::OperationCancelled) {
            qWarning() << "首次下载未按预期取消：" << job.errorString();
            return finishDemo(1);
        }
        const auto size = QFileInfo(m_resumableFilePath).size();
        if (size <= 0 || size >= kTotalBytes || !matchesRangeData(size)) {
            qWarning() << "未获得有效的下载前缀，实际字节数：" << size;
            return finishDemo(1);
        }
        qDebug().noquote() << QStringLiteral("已验证前缀 %1 字节，续传 Range: bytes=%1-").arg(size);
        startResumableAttempt(size);
    }

    void checkResumedDownload(const QCNetworkResumableDownloadJob &job, qint64 offset)
    {
        // 传输成功后，任务仍可能在长度校验、刷新或提交文件时失败。
        const auto *reply = job.reply();
        if (job.error() != NetworkError::NoError) {
            qWarning() << "续传任务失败：" << job.errorString() << "底层请求成功："
                       << (reply && reply->error() == NetworkError::NoError);
            return finishDemo(1);
        }
        if (!reply || job.existingSize() != offset || reply->httpStatusCode() != 206) {
            qWarning() << "未按前缀续传，起点：" << job.existingSize() << "状态码："
                       << (reply ? reply->httpStatusCode() : 0);
            return finishDemo(1);
        }
        if (!matchesRangeData(kTotalBytes)) {
            qWarning() << "续传文件与 httpbin 源数据不一致";
            return finishDemo(1);
        }
        qDebug() << "断点续传完成，HTTP 206，已验证" << kTotalBytes << "字节";
        finishDemo();
    }

    [[nodiscard]] bool matchesRangeData(qint64 expectedSize) const
    {
        QFile file(m_resumableFilePath);
        if (!file.open(QIODevice::ReadOnly)) {
            qWarning() << "读取续传文件失败：" << file.errorString();
            return false;
        }
        // httpbin 的 /range 从 a 开始，循环返回 26 个小写字母。
        const auto bytes = file.read(expectedSize + 1);
        if (bytes.size() != expectedSize || file.error() != QFile::NoError) {
            return false;
        }
        for (qsizetype i = 0; i < bytes.size(); ++i) {
            if (bytes.at(i) != 'a' + i % 26) {
                return false;
            }
        }
        return true;
    }

    void finishDemo(int exitCode = 0)
    {
        qDebug() << "演示结束，退出码" << exitCode;
        QCoreApplication::exit(exitCode);
    }

private:
    QCNetworkAccessManager m_manager;
    QString m_streamFilePath;
    QString m_resumableFilePath;
    bool m_cancelledOnce = false;
};

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    FileTransferDemo demo;
    QTimer::singleShot(0, &demo, &FileTransferDemo::start);

    return app.exec();
}

#include "main.moc"
