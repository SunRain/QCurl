// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

/**
 * @file
 * @brief 声明连接池管理器的内部 companion API。
 */

#ifndef QCNETWORKCONNECTIONPOOLMANAGER_P_H
#define QCNETWORKCONNECTIONPOOLMANAGER_P_H

//
//  W A R N I N G
//  -------------
//
// This file is not part of the QCurl API. It exists purely as an
// implementation detail. This header file may change from version to
// version without notice, or even be removed.
//
// We mean it.
//

#include <QString>

#include <curl/curl.h>

namespace QCurl {
class QCNetworkConnectionPoolConfig;
}

namespace QCurl::Internal {

/**
 * @brief Reply 与连接池管理器之间的内部桥接接口
 *
 * 仅供库内请求路径调用，用于把 curl handle 配置和统计逻辑收口到 private header。
 */
class QCNetworkConnectionPoolManagerInternal
{
public:
    /// 为内部 curl handle 应用连接池配置。
    [[nodiscard]] static bool configureCurlHandle(CURL *handle,
                                                  const QCNetworkConnectionPoolConfig &config,
                                                  QString *error);

    /// 记录首次进入 multi 的 Core 网络请求；重试不重复增加。
    static void recordRequestStarted();

    /// 记录一次请求完成及其传输中观测到的连接复用事实。
    static void recordRequestCompleted(bool connectionReused);
};

} // namespace QCurl::Internal

#endif // QCNETWORKCONNECTIONPOOLMANAGER_P_H
