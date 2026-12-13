// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

#include "QCNetworkMiddleware.h"

#include "QCNetworkAccessManager.h"
#include "QCNetworkReply.h"
#include "QCNetworkRequest.h"
#include "private/QCNetworkLogRedaction_p.h"
#include "private/QCNetworkMiddlewareInternal_p.h"

#include <QDebug>
#include <QSet>

#include <functional>

namespace QCurl {
namespace {

QString diagnosticError(QCNetworkReply *reply)
{
    const QString text = reply->diagnosticQueryPolicy()
                                 == QCNetworkDiagnosticQueryPolicy::RedactedUrl
                             ? QStringLiteral("[REDACTED: private transfer error]")
                             : QCNetworkLogRedaction::redactSensitiveQueryParams(
                                   reply->errorString());
    return QStringLiteral("error=%1 status=%2 %3")
        .arg(static_cast<int>(reply->error()))
        .arg(reply->httpStatusCode())
        .arg(text);
}

} // namespace

/// 记录借用本中间件的 manager；析构时逐个解除注册关系。
class QCNetworkMiddlewarePrivate
{
public:
    QSet<QCNetworkAccessManager *> registeredManagers; ///< 借用指针，不负责释放 manager。
};

QCNetworkMiddleware::QCNetworkMiddleware()
    : d_ptr(new QCNetworkMiddlewarePrivate)
{}

QCNetworkMiddleware::~QCNetworkMiddleware()
{
    const auto managers = d_ptr->registeredManagers.values();
    for (auto *manager : managers) {
        if (manager) {
            manager->removeMiddleware(this);
        }
    }
}

void QCNetworkMiddleware::onRequestPreSend(QCNetworkRequest &request)
{
    Q_UNUSED(request);
}

void QCNetworkMiddleware::onReplyCreated(QCNetworkReply *reply)
{
    Q_UNUSED(reply);
}

void QCNetworkMiddleware::onResponseReceived(QCNetworkReply *reply)
{
    Q_UNUSED(reply);
}

QString QCNetworkMiddleware::name() const
{
    return QStringLiteral("QCNetworkMiddleware");
}

void QCNetworkMiddleware::registerManager(QCNetworkAccessManager *manager)
{
    if (manager) {
        d_ptr->registeredManagers.insert(manager);
    }
}

void QCNetworkMiddleware::unregisterManager(QCNetworkAccessManager *manager)
{
    d_ptr->registeredManagers.remove(manager);
}

// ==================
// QCLoggingMiddleware Implementation
// ==================

void QCLoggingMiddleware::onRequestPreSend(QCNetworkRequest &request)
{
    qDebug() << "[QCurl Middleware] Sending request:"
             << QCNetworkLogRedaction::redactUrl(request.url(), request.diagnosticQueryPolicy());
}

void QCLoggingMiddleware::onResponseReceived(QCNetworkReply *reply)
{
    if (!reply) {
        return;
    }

    if (reply->error() == NetworkError::NoError) {
        qDebug() << "[QCurl Middleware] Response received:"
                 << QCNetworkLogRedaction::redactUrl(reply->url(), reply->diagnosticQueryPolicy());
    } else {
        qWarning() << "[QCurl Middleware] Response error:"
                   << QCNetworkLogRedaction::redactUrl(reply->url(), reply->diagnosticQueryPolicy())
                   << "Error:" << diagnosticError(reply);
    }
}

// ==================
// QCErrorHandlingMiddleware Implementation
// ==================

void QCErrorHandlingMiddleware::setErrorCallback(std::function<void(const QString &)> callback)
{
    m_errorCallback = callback;
}

void QCErrorHandlingMiddleware::onResponseReceived(QCNetworkReply *reply)
{
    if (!reply) {
        return;
    }

    if (reply->error() != NetworkError::NoError) {
        const QString errorMsg = reply->errorString();
        // 用户回调可能销毁 manager/reply，提前快照错误分类、HTTP 状态和脱敏文本。
        const QString diagnosticMsg = diagnosticError(reply);

        if (m_errorCallback) {
            m_errorCallback(errorMsg);
        }

        qWarning() << "[QCurl] Error:" << diagnosticMsg;
    }
}

// ==================
// QCUnifiedRetryPolicyMiddleware Implementation
// ==================

QCUnifiedRetryPolicyMiddleware::QCUnifiedRetryPolicyMiddleware(
    const QCNetworkRetryPolicy &defaultPolicy)
    : m_defaultPolicy(defaultPolicy)
{}

void QCUnifiedRetryPolicyMiddleware::setDefaultPolicy(const QCNetworkRetryPolicy &policy)
{
    m_defaultPolicy = policy;
}

QCNetworkRetryPolicy QCUnifiedRetryPolicyMiddleware::defaultPolicy() const
{
    return m_defaultPolicy;
}

void QCUnifiedRetryPolicyMiddleware::onRequestPreSend(QCNetworkRequest &request)
{
    if (request.isRetryPolicyExplicit()) {
        return;
    }

    request.setRetryPolicy(m_defaultPolicy);
}

} // namespace QCurl
