#ifndef TST_QCCURLMULTIDOMAINS_H
#define TST_QCCURLMULTIDOMAINS_H

#include "QCNetworkAccessManager.h"

#include <QObject>

class ResolveTestServer;

namespace QCurl {
class QCCurlHandleManager;
}

class TestQCCurlMultiDomains final : public QObject
{
    Q_OBJECT

public:
    TestQCCurlMultiDomains() = default;

private Q_SLOTS:
    void shareTransitions_data();
    void shareTransitions();
    void limitsAndAdmissionSnapshots();
    void fatalSocketActionStopsDomain_data();
    void fatalSocketActionStopsDomain();
    void idleDomainsAreBoundedAndAgeWithoutAdmission();
    void requiredResourceFailureDoesNotSend_data();
    void requiredResourceFailureDoesNotSend();
    void genericTransferClearsPrivate_data();
    void genericTransferClearsPrivate();
    void transferHandleCanBeTakenRepeatedly();
    void optionalNativeDiagnostics_data();
    void optionalNativeDiagnostics();
    void retryPinsDomainUntilTerminalState_data();
    void retryPinsDomainUntilTerminalState();
    void cookieOperationEarlyExitKeepsNativeLifetime_data();
    void cookieOperationEarlyExitKeepsNativeLifetime();
    void managerAddressReuseDoesNotInheritRetiredShare();
    void reclamationPreservesCookieStoreAndNativeDomain();
    void persistentConnectionSurvivesIsolatedDomainReclamation();

private:
    Q_DISABLE_COPY_MOVE(TestQCCurlMultiDomains)

    static void configureGenericTransferHandle(QCurl::QCCurlHandleManager &handle,
                                               const QByteArray &url,
                                               QByteArray &body);
    static QCurl::QCNetworkRequest requestFor(const ResolveTestServer &server,
                                              const QString &address);
    static QCurl::QCNetworkAccessManager::ShareHandleConfig sharing(bool cookies, bool ssl);
    static void verifyCookieSharing(QCurl::QCNetworkAccessManager &manager,
                                    ResolveTestServer &server,
                                    bool expected);
};

#endif // TST_QCCURLMULTIDOMAINS_H
