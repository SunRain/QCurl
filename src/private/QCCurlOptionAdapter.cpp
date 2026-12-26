/**
 * @file
 * @brief 实现 libcurl 参数列表构建与内部故障注入解析。
 */

#include "QCCurlOptionAdapter_p.h"

#include <QByteArray>
#include <QList>

namespace QCurl::Internal::CurlOptions {

[[nodiscard]] bool shouldForceSlistAppendFailure(const char *optionName, int appendIndex)
{
#ifdef QCURL_ENABLE_TEST_HOOKS
    const QByteArray raw = qgetenv("QCURL_TEST_FORCE_SLIST_APPEND_ERROR").trimmed();
    if (raw == "1" || raw == "all" || raw == optionName) {
        return true;
    }

    const QByteArray prefix = QByteArray(optionName) + ':';
    if (!raw.startsWith(prefix)) {
        return false;
    }
    bool ok               = false;
    const int forcedIndex = raw.mid(prefix.size()).toInt(&ok);
    return ok && forcedIndex == appendIndex;
#else
    Q_UNUSED(optionName);
    Q_UNUSED(appendIndex);
    return false;
#endif
}

namespace {

#ifdef QCURL_ENABLE_TEST_HOOKS
[[nodiscard]] bool shouldForceSetoptFailure(const char *optionName)
{
    const QByteArray raw = qgetenv("QCURL_TEST_FORCE_SETOPT_ERROR").trimmed();
    if (raw.isEmpty()) {
        return false;
    }
    if (raw == "1" || raw == "all" || raw == optionName) {
        return true;
    }
    const QList<QByteArray> options = raw.split(',');
    for (const QByteArray &option : options) {
        if (option.trimmed() == optionName) {
            return true;
        }
    }
    return false;
}
#endif

} // namespace

[[nodiscard]] bool shouldForceMultiFailure(const char *failurePoint)
{
#ifdef QCURL_ENABLE_TEST_HOOKS
    return qgetenv("QCURL_TEST_FORCE_MULTI_FAILURE").trimmed() == failurePoint;
#else
    Q_UNUSED(failurePoint);
    return false;
#endif
}

[[nodiscard]] bool buildCurlSlist(const QStringList &values,
                                  curl_slist **output,
                                  QString *error,
                                  const char *optionName)
{
    if (!output) {
        if (error) {
            *error = QStringLiteral("%1: slist output pointer is null")
                         .arg(QString::fromUtf8(optionName ? optionName : "unknown"));
        }
        return false;
    }

    int appendIndex = 1;
    for (const QString &value : values) {
        const QByteArray bytes = value.toUtf8();
        if (shouldForceSlistAppendFailure(optionName, appendIndex)) {
            if (*output) {
                curl_slist_free_all(*output);
                *output = nullptr;
            }
            if (error) {
                *error = QStringLiteral(
                             "Failed to build the %1 argument list (test fault injection)")
                             .arg(QString::fromUtf8(optionName ? optionName : "unknown"));
            }
            return false;
        }

        curl_slist *next = curl_slist_append(*output, bytes.constData());
        if (!next) {
            if (*output) {
                curl_slist_free_all(*output);
                *output = nullptr;
            }
            if (error) {
                *error = QStringLiteral("Failed to build the %1 argument list")
                             .arg(QString::fromUtf8(optionName ? optionName : "unknown"));
            }
            return false;
        }
        *output = next;
        ++appendIndex;
    }

    return true;
}

#ifdef QCURL_ENABLE_TEST_HOOKS
CURLcode forcedOptionError(const char *optionName)
{
    if (shouldForceSetoptFailure(optionName)) {
        return CURLE_BAD_FUNCTION_ARGUMENT;
    }
    // 测试环境可按 option 名定向注入 capability 缺失，用于验证降级路径。
    const QByteArray raw = qgetenv("QCURL_TEST_FORCE_CAPABILITY_ERROR");
    if (!raw.isEmpty()) {
        const QByteArray trimmed = raw.trimmed();
        if (trimmed == "1" || trimmed == "all") {
            return CURLE_NOT_BUILT_IN;
        }

        const QList<QByteArray> parts = raw.split(',');
        for (const QByteArray &part : parts) {
            if (part.trimmed() == optionName) {
                return CURLE_NOT_BUILT_IN;
            }
        }
    }
    return CURLE_OK;
}
#endif

} // namespace QCurl::Internal::CurlOptions
