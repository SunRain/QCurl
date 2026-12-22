/**
 * @file
 * @brief 实现 Blocking Extras 的请求体读取状态。
 */

#include "private/QCBlockingRequestBody_p.h"

#include <QIODevice>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace QCurl::Internal {
namespace {

qint64 resolveBytesSeekOffset(const QCBlockingRequestBodyReadState &state,
                              curl_off_t offset,
                              int origin)
{
    switch (origin) {
        case SEEK_SET:
            return static_cast<qint64>(offset);
        case SEEK_CUR:
            return state.offset + static_cast<qint64>(offset);
        case SEEK_END:
            return state.body.sizeBytes + static_cast<qint64>(offset);
        default:
            return -1;
    }
}

qint64 resolveDeviceSeekPosition(const QCBlockingRequestBodyReadState &state,
                                 const QIODevice *device,
                                 curl_off_t offset,
                                 int origin)
{
    switch (origin) {
        case SEEK_SET:
            return state.body.basePosition + static_cast<qint64>(offset);
        case SEEK_CUR:
            return device->pos() + static_cast<qint64>(offset);
        case SEEK_END:
            return state.body.basePosition + state.body.sizeBytes + static_cast<qint64>(offset);
        default:
            return -1;
    }
}

bool isDeviceSeekPositionInRange(const QCBlockingRequestBodyReadState &state, qint64 targetPosition)
{
    const qint64 endPosition = state.body.basePosition + state.body.sizeBytes;
    return targetPosition >= state.body.basePosition && targetPosition <= endPosition;
}

size_t failRead(QCBlockingRequestBodyReadState &state, const QString &message)
{
    state.failureError   = NetworkError::InputDeviceError;
    state.failureMessage = message;
    return CURL_READFUNC_ABORT;
}

int failSeek(QCBlockingRequestBodyReadState &state, const QString &message, int result)
{
    state.failureError   = NetworkError::ReplayNotSupported;
    state.failureMessage = message;
    return result;
}

size_t readDeviceBody(QCBlockingRequestBodyReadState &state, char *data, qint64 amount)
{
    QIODevice *device = state.body.device;
    if (!device) {
        return failRead(state, QStringLiteral("Blocking Extras raw body device is missing"));
    }
    if (!state.body.explicitSize && state.body.seekable && state.body.initialDeviceSize >= 0
        && device->size() != state.body.initialDeviceSize) {
        return failRead(state,
                        QStringLiteral(
                            "Blocking Extras raw body device size changed during upload"));
    }
    const qint64 read = device->read(data, amount);
    if (read < 0) {
        return failRead(state,
                        QStringLiteral(
                            "Blocking Extras raw body device read failed during upload"));
    }
    if (read == 0) {
        if (device->atEnd() && state.body.sizeBytes < 0) {
            return 0;
        }
        return failRead(
            state,
            device->atEnd()
                ? QStringLiteral("Blocking Extras raw body device ended before declared size")
                : QStringLiteral(
                      "Blocking Extras raw body device is not ready for synchronous upload"));
    }
    state.offset += read;
    return static_cast<size_t>(read);
}

} // namespace

QCBlockingRequestBody makeBlockingBytesBody(const QByteArray &body)
{
    QCBlockingRequestBody requestBody;
    requestBody.kind         = QCBlockingRequestBody::Kind::Bytes;
    requestBody.bytes        = &body;
    requestBody.sizeBytes    = body.size();
    requestBody.explicitSize = true;
    return requestBody;
}

QCBlockingRequestBody makeBlockingDeviceBody(QIODevice *device, qint64 sizeBytes, bool explicitSize)
{
    QCBlockingRequestBody requestBody;
    requestBody.kind              = QCBlockingRequestBody::Kind::Device;
    requestBody.device            = device;
    requestBody.sizeBytes         = sizeBytes;
    requestBody.explicitSize      = explicitSize;
    requestBody.basePosition      = device ? device->pos() : 0;
    requestBody.initialDeviceSize = device ? device->size() : -1;
    requestBody.seekable          = device && !device->isSequential();
    return requestBody;
}

bool isStreamingBody(const QCBlockingRequestBody &body) noexcept
{
    return body.kind == QCBlockingRequestBody::Kind::Device;
}

curl_off_t curlBodySize(const QCBlockingRequestBody &body) noexcept
{
    return static_cast<curl_off_t>(body.sizeBytes);
}

size_t readBlockingRequestBodyCallback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    auto *state = static_cast<QCBlockingRequestBodyReadState *>(userdata);
    if (!state) {
        return CURL_READFUNC_ABORT;
    }
    if (!ptr) {
        return failRead(*state, QStringLiteral("Blocking Extras upload buffer is missing"));
    }

    const auto capacity = static_cast<qint64>(size * nmemb);
    if (state->body.sizeBytes < 0) {
        if (state->body.kind != QCBlockingRequestBody::Kind::Device || capacity <= 0) {
            return failRead(*state,
                            QStringLiteral(
                                "Blocking Extras unknown-length body must use a device"));
        }
        return readDeviceBody(*state, ptr, capacity);
    }
    const qint64 remaining = state->body.sizeBytes - state->offset;
    const qint64 amount    = std::min(capacity, remaining);
    if (amount <= 0) {
        return 0;
    }

    if (state->body.kind == QCBlockingRequestBody::Kind::Bytes) {
        if (!state->body.bytes) {
            return failRead(*state, QStringLiteral("Blocking Extras request body is missing"));
        }
        std::memcpy(ptr,
                    state->body.bytes->constData() + state->offset,
                    static_cast<size_t>(amount));
        state->offset += amount;
        return static_cast<size_t>(amount);
    }

    return readDeviceBody(*state, ptr, amount);
}

Q_DECL_HIDDEN int seekBlockingRequestBodyCallback(void *userdata, curl_off_t offset, int origin)
{
    auto *state = static_cast<QCBlockingRequestBodyReadState *>(userdata);
    if (!state) {
        return CURL_SEEKFUNC_FAIL;
    }

    if (state->body.kind == QCBlockingRequestBody::Kind::Bytes) {
        const qint64 targetOffset = resolveBytesSeekOffset(*state, offset, origin);
        if (targetOffset < 0 || targetOffset > state->body.sizeBytes) {
            return failSeek(*state,
                            QStringLiteral(
                                "Blocking Extras request body replay seek target is out of range"),
                            CURL_SEEKFUNC_FAIL);
        }
        state->offset = targetOffset;
        return CURL_SEEKFUNC_OK;
    }

    QIODevice *device = state->body.device;
    if (!device || !state->body.seekable) {
        return failSeek(*state,
                        QStringLiteral(
                            "Blocking Extras raw body device does not support replay seek"),
                        CURL_SEEKFUNC_CANTSEEK);
    }

    const qint64 targetPosition = resolveDeviceSeekPosition(*state, device, offset, origin);
    if (!isDeviceSeekPositionInRange(*state, targetPosition)) {
        return failSeek(*state,
                        QStringLiteral(
                            "Blocking Extras raw body replay seek target is out of range"),
                        CURL_SEEKFUNC_FAIL);
    }
    if (!device->seek(targetPosition)) {
        return failSeek(*state,
                        QStringLiteral("Blocking Extras raw body replay seek failed"),
                        CURL_SEEKFUNC_FAIL);
    }

    state->offset = targetPosition - state->body.basePosition;
    return CURL_SEEKFUNC_OK;
}

} // namespace QCurl::Internal
