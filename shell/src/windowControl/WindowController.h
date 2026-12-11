#pragma once

#include "ApplicationController.h"
#include "WindowControlClient.h"
#include <QElapsedTimer>
#include <QMap>

class SessionController;
class QTimer;

class WindowController : public QObject
{
        Q_OBJECT

public:
        WindowController(
                SessionController &session,
                ApplicationController &applications,
                WindowControlClient &client,
                int windowReadyTimeoutMs = 10000,
                QObject *parent = nullptr);
        [[nodiscard]] bool canUnlock() const;
        [[nodiscard]] bool canLaunchApplications() const;
        [[nodiscard]] bool isApplicationVisible() const;
        void requestUnlock(const QString &password);
        void requestLock();
        bool requestApplication(const QString &id);
        void requestHome();
        bool requestStop(const QString &id);
        void reportProcessStarted(quint64 runId, qint64 processId);

signals:
        void stateChanged();
        void lockScreenRequested();
        void applicationError(const QString &id, const QString &message);
        void recoveryRequested();

private:
        void changeMode(WindowControlClient::Mode mode);
        void changeLockState(quint32 generation, WindowControlClient::LockState state);
        void applyLock(quint32 serial, quint32 generation, bool locked);
        void sessionChanged();
        void prepareLockScreen();
        void sendLock(bool locked);
        void fail(const QString &message);
        void synchronizeApplications();
        void registerApplications();
        void reconcilePresentation();
        void activateShell(bool force = false);
        void changeApplicationWindow(quint64 runId, WindowControlClient::WindowState state);
        void finishApplicationRequest(quint32 serial, WindowControlClient::Result result);
        void registrationFinished(quint64 runId, WindowControlClient::Result result);
        void activationFinished(quint32 serial, quint64 runId, WindowControlClient::Result result);
        void watchApplicationWindow(quint64 runId);
        void cancelWindowTimeout(quint64 runId);
        void stopApplication(quint64 runId, const QString &message);
        [[nodiscard]] quint64 desiredRun() const;

        struct ApplicationRun
        {
                QString id;
                qint64 processId = 0;
                ApplicationController::State state = ApplicationController::State::Starting;
                bool registrationRequested = false;
                bool registered = false;
                bool rejected = false;
                bool hadWindow = false;
                QTimer *windowTimer = nullptr;
                WindowControlClient::WindowState windowState
                        = WindowControlClient::WindowState::Unavailable;
        };
        enum class Action { Register, Unregister, Activate, Shell };
        struct ApplicationRequest
        {
                Action action;
                quint64 runId;
        };

        SessionController &session;
        ApplicationController &applications;
        WindowControlClient &client;
        const int windowReadyTimeoutMs;
        WindowControlClient::Mode mode = WindowControlClient::Mode::Discovering;
        WindowControlClient::LockState compositorState
                = WindowControlClient::LockState::AwaitingLockScreen;
        quint32 generation = 0;
        quint32 pendingSerial = 0;
        quint32 pendingGeneration = 0;
        bool pendingLocked = true;
        bool lockConfirmed = false;
        QMap<quint64, ApplicationRun> runs;
        QMap<quint32, ApplicationRequest> applicationRequests;
        quint32 presentationSerial = 0;
        quint64 presentationRun = 0;
        quint64 activeRun = 0;
        quint32 lastPresentationSerial = 0;

        QElapsedTimer responseTimer;
        QString measuredApplication;
        quint32 measuredSerial = 0;
};
