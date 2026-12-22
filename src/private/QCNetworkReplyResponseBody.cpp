// 下述 Qt 版权与许可声明适用于从 qbytedata_p.h 迁入的 QCByteDataBuffer 实现。
/****************************************************************************
**
** Copyright (C) 2016 The Qt Company Ltd.
** Contact: https://www.qt.io/licensing/
**
** This file is part of the QtCore module of the Qt Toolkit.
**
** $QT_BEGIN_LICENSE:LGPL$
** Commercial License Usage
** Licensees holding valid commercial Qt licenses may use this file in
** accordance with the commercial license agreement provided with the
** Software or, alternatively, in accordance with the terms contained in
** a written agreement between you and The Qt Company. For licensing terms
** and conditions see https://www.qt.io/terms-conditions. For further
** information use the contact form at https://www.qt.io/contact-us.
**
** GNU Lesser General Public License Usage
** Alternatively, this file may be used under the terms of the GNU Lesser
** General Public License version 3 as published by the Free Software
** Foundation and appearing in the file LICENSE.LGPL3 included in the
** packaging of this file. Please review the following information to
** ensure the GNU Lesser General Public License version 3 requirements
** will be met: https://www.gnu.org/licenses/lgpl-3.0.html.
**
** GNU General Public License Usage
** Alternatively, this file may be used under the terms of the GNU
** General Public License version 2.0 or (at your option) the GNU General
** Public license version 3 or any later version approved by the KDE Free
** Qt Foundation. The licenses are as published by the Free Software
** Foundation and appearing in the file LICENSE.GPL2 and LICENSE.GPL3
** included in the packaging of this file. Please review the following
** information to ensure the GNU General Public License requirements will
** be met: https://www.gnu.org/licenses/gpl-2.0.html and
** https://www.gnu.org/licenses/gpl-3.0.html.
**
** $QT_END_LICENSE$
**
****************************************************************************/

/**
 * @file
 * @brief 实现字节缓冲、响应消费与有界候选收集，显式重置当前 attempt。
 */

#include "private/QCNetworkReplyResponse_p.h"
#include "qbytedata_p.h"

#include <utility>

namespace QCurl {

void QCByteDataBuffer::append(QByteArray data)
{
    if (data.isEmpty()) {
        return;
    }
    m_bufferCompleteSize += data.size();
    m_buffers.append(std::move(data));
}

QByteArray QCByteDataBuffer::readAll()
{
    if (m_buffers.size() == 1) {
        m_bufferCompleteSize = 0;
        return m_buffers.takeFirst();
    }
    QByteArray result;
    result.reserve(m_bufferCompleteSize);
    for (const auto &buffer : std::as_const(m_buffers)) {
        result.append(buffer);
    }
    clear();
    return result;
}

void QCByteDataBuffer::clear()
{
    m_buffers.clear();
    m_bufferCompleteSize = 0;
}

} // namespace QCurl

namespace QCurl::Internal {

bool QCReplyResponse::appendBody(QByteArrayView bytes)
{
    constexpr qint64 kMaximumUnreadBodyBytes = 1024 * 1024;
    if (requiresBoundedRetention()
        && bytes.size() > kMaximumUnreadBodyBytes - m_bodyBuffer.byteAmount()) {
        return false;
    }
    if (requiresBoundedRetention()) {
        releaseCacheCandidate();
    }
    const QByteArray chunk(bytes.data(), bytes.size());
    m_bodyBuffer.append(chunk);
    if (m_cacheLimit >= 0) {
        if (chunk.size() <= m_cacheLimit - m_cacheBody.size()) {
            m_cacheBody.append(chunk);
        } else {
            releaseCacheCandidate();
        }
    }
    return true;
}

void QCReplyResponse::setDeliveryConstraint(ReplyDeliveryConstraint constraint)
{
    m_deliveryConstraint = constraint;
    if (requiresBoundedRetention()) {
        releaseCacheCandidate();
    }
}

bool QCReplyResponse::deliveryAllowed() const noexcept
{
    if (!m_targetConfirmed) {
        return false;
    }
    const bool redirect = m_status == 301 || m_status == 302 || m_status == 303 || m_status == 307
                          || m_status == 308;
    return m_deliveryConstraint == ReplyDeliveryConstraint::Unrestricted
           || (!redirect
               && (m_deliveryConstraint != ReplyDeliveryConstraint::RejectRedirectsAndErrors
                   || m_status < 400));
}

bool QCReplyResponse::requiresBoundedRetention() const noexcept
{
    return m_deliveryConstraint != ReplyDeliveryConstraint::Unrestricted && !deliveryAllowed();
}

QByteArray QCReplyResponse::takeAvailableBody()
{
    QByteArray body = m_bodyBuffer.readAll();
    if (!body.isEmpty()) {
        m_bodyDelivered = true;
    }
    return body;
}

void QCReplyResponse::beginCacheCollection(qint64 limit)
{
    m_cacheBody  = QByteArray();
    m_cacheLimit = limit;
}

void QCReplyResponse::releaseCacheCandidate()
{
    m_cacheBody  = QByteArray();
    m_cacheLimit = -1;
}

void QCReplyResponse::resetForAttempt()
{
    collectExchangeTiming(false);
    m_bodyBuffer.clear();
    releaseCacheCandidate();
    m_headerData.clear();
    m_pendingNativeHeaders          = 0;
    m_nextHeaderOffset              = 0;
    m_cumulativeOrdinaryHeaderBytes = 0;
    m_blockRedirectCount            = 0;
    m_requestPending                = false;
    resetHeaderBlock();
    m_status              = 0;
    m_authoritativeStatus = false;
    m_bodyDelivered       = false;
}

bool QCReplyResponse::applyCachedBody(const QByteArray &body, bool replace)
{
    constexpr qint64 kMaximumUnreadBodyBytes = 1024 * 1024;
    const qint64 retained                    = replace ? 0 : m_bodyBuffer.byteAmount();
    if (requiresBoundedRetention() && body.size() > kMaximumUnreadBodyBytes - retained) {
        return false;
    }
    if (replace) {
        m_bodyBuffer.clear();
    }
    m_bodyBuffer.append(body);
    // 拒读路径只使用原有消费缓冲，不另外保留一份缓存正文。
    if (requiresBoundedRetention()) {
        releaseCacheCandidate();
    } else if (m_cacheLimit >= 0) {
        m_cacheBody = body;
    }
    return true;
}

} // namespace QCurl::Internal
