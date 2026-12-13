// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

#include "QCNetworkRequestPriority.h"

namespace QCurl {

int registerQCNetworkRequestPriorityMetaType()
{
    // 函数内静态值确保整个进程只注册一次 canonical name。
    static const int kMetaTypeId = qRegisterMetaType<QCNetworkRequestPriority>(
        "QCurl::QCNetworkRequestPriority");
    return kMetaTypeId;
}

QString toString(QCNetworkRequestPriority priority)
{
    switch (priority) {
        case QCNetworkRequestPriority::VeryLow:
            return QStringLiteral("VeryLow");
        case QCNetworkRequestPriority::Low:
            return QStringLiteral("Low");
        case QCNetworkRequestPriority::Normal:
            return QStringLiteral("Normal");
        case QCNetworkRequestPriority::High:
            return QStringLiteral("High");
        case QCNetworkRequestPriority::VeryHigh:
            return QStringLiteral("VeryHigh");
        case QCNetworkRequestPriority::Critical:
            return QStringLiteral("Critical");
    }
    return QStringLiteral("Unknown");
}

QCNetworkRequestPriority fromString(const QString &str, bool *ok)
{
    QString lowerStr = str.toLower();

    if (lowerStr == QStringLiteral("verylow")) {
        if (ok) {
            *ok = true;
        }
        return QCNetworkRequestPriority::VeryLow;
    } else if (lowerStr == QStringLiteral("low")) {
        if (ok) {
            *ok = true;
        }
        return QCNetworkRequestPriority::Low;
    } else if (lowerStr == QStringLiteral("normal")) {
        if (ok) {
            *ok = true;
        }
        return QCNetworkRequestPriority::Normal;
    } else if (lowerStr == QStringLiteral("high")) {
        if (ok) {
            *ok = true;
        }
        return QCNetworkRequestPriority::High;
    } else if (lowerStr == QStringLiteral("veryhigh")) {
        if (ok) {
            *ok = true;
        }
        return QCNetworkRequestPriority::VeryHigh;
    } else if (lowerStr == QStringLiteral("critical")) {
        if (ok) {
            *ok = true;
        }
        return QCNetworkRequestPriority::Critical;
    }

    if (ok) {
        *ok = false;
    }
    return QCNetworkRequestPriority::Normal; // 默认返回 Normal
}

} // namespace QCurl
