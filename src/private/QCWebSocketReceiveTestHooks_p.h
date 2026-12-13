#ifndef QCURL_QCWEBSOCKETRECEIVETESTHOOKS_P_H
#define QCURL_QCWEBSOCKETRECEIVETESTHOOKS_P_H

#ifdef QCURL_ENABLE_TEST_HOOKS

#include <QtGlobal>

#include <curl/curl.h>

namespace QCurl {

class QCWebSocketPrivate;

namespace Internal {

enum class WebSocketReceivePhase {
    NativeReceive,
    BudgetExhausted,
    ContinuationQueued,
    ContinuationStarted,
};

struct WebSocketReceiveObservation
{
    QCWebSocketPrivate *socket;
    WebSocketReceivePhase phase;
    quint64 generation; // Captured task generation, including callbacks from an older connection.
    int iteration;
    CURLcode result;
};

/// Read-only observation of native reads and continuation scheduling. Queue socket actions;
/// never modify the socket or process events synchronously from an observer.
using WebSocketReceiveObserver = void (*)(const WebSocketReceiveObservation &);
Q_DECL_HIDDEN void setWebSocketReceiveObserverForTest(WebSocketReceiveObserver observer);

} // namespace Internal
} // namespace QCurl

#endif // QCURL_ENABLE_TEST_HOOKS
#endif // QCURL_QCWEBSOCKETRECEIVETESTHOOKS_P_H
