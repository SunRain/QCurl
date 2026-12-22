#ifndef TST_QCNETWORKCOOKIEBRIDGE_H
#define TST_QCNETWORKCOOKIEBRIDGE_H

#include <QObject>

class TestQCNetworkCookieBridge : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();
    void failureResultPolicyCode_data();
    void failureResultPolicyCode();
    void pendingCommandsDuringDestruction_data();
    void pendingCommandsDuringDestruction();
    void testImportExportRoundTrip();
    void testExportFilter_HostAndPathIsolation();
    void secureCookieExportUsesSafeSchemes_data();
    void secureCookieExportUsesSafeSchemes();
    void testClearAllCookies();
    void expiredImportsDeleteExisting_data();
    void expiredImportsDeleteExisting();
    void testImportRejectsInvalidCookieBeforeMutation();
    void testRequiredSetupOptionFailureIsStructuredAndRedacted();
    void testRequiredEasyShareOptionFailure();
    void testRequiredShareCookieOptionFailure();
    void testExportRequiredSetupOptionFailure();
    void testRequiredClearAllFailurePreservesStore();
    void testRequiredClearFlushFailureIsPersistenceFailure();
    void testPartialImportFailureRollsBackSnapshot();
    void testSnapshotFailureRejectsBeforeMutation();
    void testRollbackFailurePoisonsCookieStore();
    void testFlushFailureIsPersistenceFailure();
};

#endif
