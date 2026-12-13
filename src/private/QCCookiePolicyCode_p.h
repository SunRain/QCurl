/**
 * @file
 * @brief 定义现有 Cookie 私有诊断文本码，不替代 QCCookieAsyncError 分类。
 */

#ifndef QCCOOKIEPOLICYCODE_P_H
#define QCCOOKIEPOLICYCODE_P_H

#include <QLatin1StringView>

namespace QCurl::Internal::cookiepolicy {

inline constexpr QLatin1StringView kApplied("cookie.applied");
inline constexpr QLatin1StringView kApplyFailedRolledBack("cookie.apply_failed_rolled_back");
inline constexpr QLatin1StringView kClearFailed("cookie.clear_failed");
inline constexpr QLatin1StringView kExportFailed("cookie.export_failed");
inline constexpr QLatin1StringView kExportParseFailed("cookie.export_parse_failed");
inline constexpr QLatin1StringView kHandleInitFailed("cookie.handle_init_failed");
inline constexpr QLatin1StringView kInvalidInput("cookie.invalid_input");
inline constexpr QLatin1StringView kInvalidManager("cookie.invalid_manager");
inline constexpr QLatin1StringView kMultiUnavailable("cookie.multi_unavailable");
inline constexpr QLatin1StringView kOptionApplied("cookie.option_applied");
inline constexpr QLatin1StringView kPersistenceFailed("cookie.persistence_failed");
inline constexpr QLatin1StringView kRequiredOptionFailed("cookie.required_option_failed");
inline constexpr QLatin1StringView kRollbackFailed("cookie.rollback_failed");
inline constexpr QLatin1StringView kShareBusy("cookie.share_busy");
inline constexpr QLatin1StringView kShareContextUnavailable("cookie.share_context_unavailable");
inline constexpr QLatin1StringView kShareDisabled("cookie.share_disabled");
inline constexpr QLatin1StringView kShareInitFailed("cookie.share_init_failed");
inline constexpr QLatin1StringView kSnapshotFailed("cookie.snapshot_failed");
inline constexpr QLatin1StringView kStorePoisoned("cookie.store_poisoned");
inline constexpr QLatin1StringView kValidated("cookie.validated");

} // namespace QCurl::Internal::cookiepolicy

#endif // QCCOOKIEPOLICYCODE_P_H
