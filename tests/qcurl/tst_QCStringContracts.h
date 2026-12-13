#ifndef TST_QCSTRINGCONTRACTS_H
#define TST_QCSTRINGCONTRACTS_H

#include <QObject>

class TestQCStringContracts : public QObject
{
    Q_OBJECT

public:
    TestQCStringContracts() = default;

private Q_SLOTS:
    void namedVocabulary();
    void optionIdentityAndFaultInjection();
    void protocolValues_data();
    void protocolValues();
    void invalidProtocols_data();
    void invalidProtocols();
    void initialProtocolRestriction_data();
    void initialProtocolRestriction();
    void redirectProtocolRestriction_data();
    void redirectProtocolRestriction();
    void encodingStates_data();
    void encodingStates();
    void effectiveHeaderValues_data();
    void effectiveHeaderValues();
    void policyValidation_data();
    void policyValidation();
    void sensitiveRedirectAuthorization_data();
    void sensitiveRedirectAuthorization();

private:
    Q_DISABLE_COPY_MOVE(TestQCStringContracts)
};

#endif
