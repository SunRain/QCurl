// SPDX-License-Identifier: MIT
// Copyright (c) 2025 QCurl Project

/**
 * @file
 * @brief 声明请求/响应中间件接口。
 */

#ifndef QCNETWORKMIDDLEWARE_H
#define QCNETWORKMIDDLEWARE_H

#include "QCGlobal.h"

#include <QScopedPointer>
#include <QString>

namespace QCurl {

class QCNetworkAccessManager;
class QCNetworkMiddlewarePrivate;
class QCNetworkRequest;
class QCNetworkReply;

/**
 * @brief 网络请求/响应中间件接口
 *
 * 中间件可用于：
 * - 请求前拦截：添加通用Header、签名、日志等
 * - 响应后拦截：统一错误处理、数据转换、日志等
 * - 链式执行：支持多个中间件顺序执行
 *
 *
 * @example
 * @code
 * class AuthMiddleware : public QCNetworkMiddleware {
 *     void onRequestPreSend(QCNetworkRequest &request) override {
 *         request.setRawHeader("Authorization", generateToken());
 *     }
 * };
 *
 * AuthMiddleware auth;
 * manager->addMiddleware(&auth); // manager 不持有 middleware 所有权
 * @endcode
 *
 * @note QObject 借用合同：回调中的 reply 裸指针只在当次 manager owner-thread 调用内有效，
 * 不得跨异步边界保存。manager 对 middleware 本身也是 non-owning 借用，调用方必须保活至
 * unregister 或 manager 销毁。
 * 每个请求在首次回调前固定注册关系和顺序。注销立即结束尚未开始及后续阶段的回调；
 * 再次注册（即使地址相同）仅参与新请求。回调中新增中间件可参与嵌套的新请求。
 */
class QCURL_EXPORT QCNetworkMiddleware
{
public:
    /// 构造中间件基类。
    QCNetworkMiddleware();
    /// 通过多态接口释放中间件对象。
    virtual ~QCNetworkMiddleware();

    Q_DISABLE_COPY_MOVE(QCNetworkMiddleware)

    /**
     * @brief 请求发送前拦截
     * @param request 网络请求对象
     *
     * 在请求发送前调用，可以修改请求参数。
     */
    virtual void onRequestPreSend(QCNetworkRequest &request);

    /**
     * @brief Reply 创建后拦截
     * @param reply 网络响应对象
     *
     * 在 QCNetworkReply 构造完成后调用。开启调度时须等本回调返回后才会提交调度，
     * 不应在回调内阻塞等待该请求完成。
     * 适合用于挂接观测/日志（例如订阅 retryAttempt/finished 等信号）。
     */
    virtual void onReplyCreated(QCNetworkReply *reply);

    /**
     * @brief 响应接收后拦截
     * @param reply 网络响应对象
     *
     * 在 reply 的 finished() 通知中调用，可读取响应或取消错误。令牌析构取消时，
     * 存活 reply 的通知延迟分发；注销中间件、销毁 reply 或停止事件循环时不保证调用，
     * 不能把此钩子作为任意销毁路径上必达的资源析构函数。
     * 下载任务优先消费正文和处理终态；此处只能读到剩余字节。
     */
    virtual void onResponseReceived(QCNetworkReply *reply);

    /**
     * @brief 中间件名称
     * @return 中间件的标识名称
     */
    virtual QString name() const;

private:
    void registerManager(QCNetworkAccessManager *manager);
    void unregisterManager(QCNetworkAccessManager *manager);

    QScopedPointer<QCNetworkMiddlewarePrivate> d_ptr;

    friend class QCNetworkAccessManager;
};

} // namespace QCurl

#endif // QCNETWORKMIDDLEWARE_H
