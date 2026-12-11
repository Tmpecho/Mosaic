#include "WindowController.h"
#include "ApplicationCatalog.h"
#include "sessionController.h"
#include <QDebug>
#include <QSet>
#include <QTimer>

WindowController::WindowController(
        SessionController &session,
        ApplicationController &applications,
        WindowControlClient &client,
        int windowReadyTimeoutMs,
        QObject *parent)
        : QObject(parent)
        , session(session)
        , applications(applications)
        , client(client)
        , windowReadyTimeoutMs(windowReadyTimeoutMs)
{
        Q_ASSERT(windowReadyTimeoutMs > 0);
        session.setUnlockConfirmationRequired(true);
        connect(&client, &WindowControlClient::modeChanged, this, &WindowController::changeMode);
        connect(&client,
                &WindowControlClient::lockStateChanged,
                this,
                &WindowController::changeLockState);
        connect(&client, &WindowControlClient::lockApplied, this, &WindowController::applyLock);
        connect(&client, &WindowControlClient::lockRequested, this, [this] {
                if (mode == WindowControlClient::Mode::Managed && !pendingSerial
                    && compositorState == WindowControlClient::LockState::AwaitingLockScreen)
                        prepareLockScreen();
        });
        connect(&client,
                &WindowControlClient::requestFailed,
                this,
                [this](quint32 serial, quint32 requestGeneration, const QString &message) {
                        if (serial == pendingSerial && requestGeneration == pendingGeneration)
                                fail(message);
                });
        connect(&client, &WindowControlClient::errorOccurred, this, &WindowController::fail);
        connect(&client, &WindowControlClient::homeRequested, this, &WindowController::requestHome);
        connect(&client,
                &WindowControlClient::applicationWindowChanged,
                this,
                &WindowController::changeApplicationWindow);
        connect(&client,
                &WindowControlClient::requestFinished,
                this,
                &WindowController::finishApplicationRequest);
        connect(&applications,
                &ApplicationController::stateChanged,
                this,
                &WindowController::synchronizeApplications);
        connect(&session, &SessionController::stateChanged, this, &WindowController::sessionChanged);
        synchronizeApplications();
}

bool WindowController::canUnlock() const
{
        return session.state() == SessionController::State::LOCKED
               && (mode == WindowControlClient::Mode::Desktop
                   || (mode == WindowControlClient::Mode::Managed && lockConfirmed && !pendingSerial
                       && compositorState == WindowControlClient::LockState::Locked));
}

bool WindowController::canLaunchApplications() const
{
        return session.state() == SessionController::State::UNLOCKED
               && (mode == WindowControlClient::Mode::Desktop
                   || (mode == WindowControlClient::Mode::Managed && !pendingSerial
                       && compositorState == WindowControlClient::LockState::Unlocked));
}

bool WindowController::isApplicationVisible() const
{
        const auto run = runs.constFind(activeRun);
        return mode == WindowControlClient::Mode::Managed && canLaunchApplications()
               && run != runs.cend() && run->windowState == WindowControlClient::WindowState::Ready;
}

void WindowController::requestUnlock(const QString &password)
{
        if (canUnlock())
                session.requestUnlock(password);
}

void WindowController::requestLock()
{
        session.lock();
}

bool WindowController::requestApplication(const QString &id)
{
        if (!canLaunchApplications())
                return false;
        if (mode == WindowControlClient::Mode::Managed
            && id != applications.desiredApplicationId()) {
                responseTimer.start();
                measuredApplication = id;
                measuredSerial = 0;
        }
        if (applications.requestApplication(id))
                return true;
        responseTimer.invalidate();
        return false;
}

void WindowController::requestHome()
{
        if (!canLaunchApplications())
                return;
        responseTimer.invalidate();
        applications.requestClose();
        if (mode == WindowControlClient::Mode::Managed)
                activateShell();
}

bool WindowController::requestStop(const QString &id)
{
        return canLaunchApplications() && applications.requestStop(id);
}

void WindowController::reportProcessStarted(quint64 runId, qint64 processId)
{
        const auto run = runs.find(runId);
        if (run == runs.end())
                return;
        run->processId = processId;
        registerApplications();
        reconcilePresentation();
}

void WindowController::changeMode(WindowControlClient::Mode next)
{
        if (mode == WindowControlClient::Mode::Failed)
                return;
        if (next == WindowControlClient::Mode::Failed) {
                fail(QStringLiteral("Window control connection failed"));
                return;
        }
        if (mode == WindowControlClient::Mode::Managed && next != mode) {
                fail(QStringLiteral("Window control connection lost"));
                return;
        }
        mode = next;
        if (mode == WindowControlClient::Mode::Desktop) {
                session.setUnlockConfirmationRequired(false);
        } else {
                session.setUnlockConfirmationRequired(true);
                session.lock();
                lockConfirmed = false;
                pendingSerial = 0;
        }
        registerApplications();
        reconcilePresentation();
        emit stateChanged();
}

void WindowController::changeLockState(quint32 nextGeneration, WindowControlClient::LockState state)
{
        if (mode != WindowControlClient::Mode::Managed)
                return;
        if (nextGeneration == 0) {
                fail(QStringLiteral("Compositor lock generation exhausted"));
                return;
        }
        const bool changed = nextGeneration != generation;
        generation = nextGeneration;
        compositorState = state;
        if (state == WindowControlClient::LockState::AwaitingLockScreen) {
                if (changed || !pendingSerial)
                        prepareLockScreen();
        } else if (
                changed && pendingSerial && pendingLocked
                && state == WindowControlClient::LockState::Locked) {
                pendingGeneration = generation;
        } else if (
                changed
                || (state == WindowControlClient::LockState::Unlocked && session.isLocked()
                    && !pendingSerial)) {
                prepareLockScreen();
        }
        emit stateChanged();
}

void WindowController::prepareLockScreen()
{
        pendingSerial = 0;
        lockConfirmed = false;
        presentationSerial = 0;
        presentationRun = 0;
        activeRun = 0;
        compositorState = WindowControlClient::LockState::AwaitingLockScreen;
        session.lock();
        emit lockScreenRequested();
        sendLock(true);
}

void WindowController::sendLock(bool locked)
{
        pendingGeneration = generation;
        pendingLocked = locked;
        pendingSerial = client.setLocked(generation, locked);
        if (pendingSerial)
                lastPresentationSerial = pendingSerial;
        else
                fail(QStringLiteral("Could not request compositor lock transition"));
}

void WindowController::applyLock(quint32 serial, quint32 appliedGeneration, bool locked)
{
        if (mode != WindowControlClient::Mode::Managed || !pendingSerial || serial != pendingSerial
            || appliedGeneration != generation || appliedGeneration != pendingGeneration
            || locked != pendingLocked)
                return;
        pendingSerial = 0;
        lockConfirmed = locked;
        if (locked) {
                compositorState = WindowControlClient::LockState::Locked;
        } else {
                compositorState = WindowControlClient::LockState::Unlocked;
                session.confirmUnlock();
        }
        reconcilePresentation();
        emit stateChanged();
}

void WindowController::sessionChanged()
{
        if (session.isLocked()) {
                responseTimer.invalidate();
                presentationSerial = 0;
                presentationRun = 0;
                activeRun = 0;
                applications.requestClose();
        }
        if (mode == WindowControlClient::Mode::Managed) {
                if (session.state() == SessionController::State::UNLOCKING) {
                        if (lockConfirmed
                            && compositorState == WindowControlClient::LockState::Locked)
                                sendLock(false);
                        else
                                fail(QStringLiteral(
                                        "Unlock requested without an enforced lock screen"));
                } else if (
                        session.state() == SessionController::State::LOCKED
                        && (compositorState == WindowControlClient::LockState::Unlocked
                            || (pendingSerial && !pendingLocked))) {
                        prepareLockScreen();
                }
        }
        reconcilePresentation();
        emit stateChanged();
}

void WindowController::synchronizeApplications()
{
        if (responseTimer.isValid() && measuredApplication != applications.desiredApplicationId())
                responseTimer.invalidate();
        bool presentationLost = false;
        QSet<quint64> live;
        const auto *catalog = applications.catalog();
        for (int row = 0; row < catalog->rowCount(); ++row) {
                const auto id = catalog->index(row).data(ApplicationCatalog::IdRole).toString();
                const auto state = applications.applicationState(id);
                if (!state || !state->runId)
                        continue;
                live.insert(state->runId);
                auto &run = runs[state->runId];
                run.id = id;
                run.state = state->state;
        }
        const auto previous = runs.keys();
        for (const auto runId : previous) {
                if (runs.value(runId).state == ApplicationController::State::Stopping)
                        cancelWindowTimeout(runId);
                if (live.contains(runId))
                        continue;
                cancelWindowTimeout(runId);
                const auto run = runs.take(runId);
                presentationLost = presentationLost || activeRun == runId;
                if (mode == WindowControlClient::Mode::Managed && run.registrationRequested) {
                        const auto serial = client.unregisterApplication(runId);
                        if (!serial) {
                                fail(QStringLiteral("Could not unregister application"));
                                return;
                        }
                        applicationRequests.insert(serial, {Action::Unregister, runId});
                }
        }
        registerApplications();
        reconcilePresentation();
        if (presentationLost)
                emit stateChanged();
}

void WindowController::registerApplications()
{
        if (mode != WindowControlClient::Mode::Managed)
                return;
        for (const auto runId : runs.keys())
                watchApplicationWindow(runId);
        for (auto run = runs.begin(); run != runs.end(); ++run) {
                if (run->registrationRequested
                    || run->state == ApplicationController::State::Stopping)
                        continue;
                if (!run->processId)
                        return;
                const auto serial = client.registerApplication(run->id, run.key(), run->processId);
                if (!serial) {
                        fail(QStringLiteral("Could not register application"));
                        return;
                }
                run->registrationRequested = true;
                applicationRequests.insert(serial, {Action::Register, run.key()});
        }
}

quint64 WindowController::desiredRun() const
{
        const auto state = applications.applicationState(applications.foregroundApplicationId());
        return state && state->state == ApplicationController::State::Running ? state->runId : 0;
}

void WindowController::reconcilePresentation()
{
        if (mode != WindowControlClient::Mode::Managed || !canLaunchApplications())
                return;
        const auto runId = desiredRun();
        const auto run = runs.constFind(runId);
        if (run == runs.cend() || !run->registered || run->rejected
            || run->windowState != WindowControlClient::WindowState::Ready) {
                activateShell();
                return;
        }
        if ((presentationSerial && presentationRun == runId)
            || (!presentationSerial && activeRun == runId))
                return;
        const auto serial = client.activateApplication(runId);
        if (!serial) {
                fail(QStringLiteral("Could not request application activation"));
                return;
        }
        presentationSerial = serial;
        presentationRun = runId;
        if (responseTimer.isValid() && run->id == measuredApplication)
                measuredSerial = serial;
        applicationRequests.insert(serial, {Action::Activate, runId});
}

void WindowController::activateShell(bool force)
{
        if ((presentationSerial && !presentationRun)
            || (!force && !presentationSerial && !activeRun))
                return;
        const auto serial = client.activateShell();
        if (!serial) {
                fail(QStringLiteral("Could not request shell activation"));
                return;
        }
        presentationSerial = serial;
        presentationRun = 0;
        applicationRequests.insert(serial, {Action::Shell, 0});
}

void WindowController::changeApplicationWindow(quint64 runId, WindowControlClient::WindowState state)
{
        const auto run = runs.find(runId);
        if (mode != WindowControlClient::Mode::Managed || run == runs.end())
                return;
        if (state != WindowControlClient::WindowState::Ready && activeRun == runId) {
                run->windowState = state;
                emit stateChanged();
        }
        if (run->rejected || run->state == ApplicationController::State::Stopping)
                return;
        run->windowState = state;
        if (state == WindowControlClient::WindowState::Ready) {
                run->hadWindow = true;
                cancelWindowTimeout(runId);
        } else if (run->hadWindow) {
                stopApplication(runId, QStringLiteral("Application closed its last window"));
                return;
        }
        reconcilePresentation();
}

void WindowController::watchApplicationWindow(quint64 runId)
{
        const auto run = runs.find(runId);
        if (run == runs.end() || !run->processId || run->hadWindow || run->windowTimer
            || run->rejected || run->state == ApplicationController::State::Stopping)
                return;
        auto *timer = new QTimer(this);
        run->windowTimer = timer;
        timer->setSingleShot(true);
        connect(timer, &QTimer::timeout, this, [this, runId] {
                stopApplication(runId, QStringLiteral("Application did not open a window"));
        });
        timer->start(windowReadyTimeoutMs);
}

void WindowController::cancelWindowTimeout(quint64 runId)
{
        const auto run = runs.find(runId);
        if (run == runs.end() || !run->windowTimer)
                return;
        run->windowTimer->stop();
        run->windowTimer->deleteLater();
        run->windowTimer = nullptr;
}

void WindowController::stopApplication(quint64 runId, const QString &message)
{
        const auto run = runs.find(runId);
        if (run == runs.end() || run->rejected
            || run->state == ApplicationController::State::Stopping)
                return;
        if (run->id == measuredApplication)
                responseTimer.invalidate();
        run->rejected = true;
        cancelWindowTimeout(runId);
        const auto id = run->id;
        applications.requestStop(id);
        emit applicationError(id, message);
}

void WindowController::finishApplicationRequest(quint32 serial, WindowControlClient::Result result)
{
        const auto pending = applicationRequests.find(serial);
        if (mode != WindowControlClient::Mode::Managed || pending == applicationRequests.end())
                return;
        const auto request = *pending;
        applicationRequests.erase(pending);
        if (result == WindowControlClient::Result::Unauthorized
            || result == WindowControlClient::Result::InvalidSerial
            || result == WindowControlClient::Result::Revoked) {
                fail(QStringLiteral("Compositor rejected application control"));
                return;
        }
        switch (request.action) {
        case Action::Register:
                registrationFinished(request.runId, result);
                break;
        case Action::Activate:
        case Action::Shell:
                activationFinished(serial, request.runId, result);
                break;
        case Action::Unregister:
                if (result == WindowControlClient::Result::TimedOut)
                        fail(QStringLiteral("Application cleanup timed out"));
                break;
        }
}

void WindowController::registrationFinished(quint64 runId, WindowControlClient::Result result)
{
        const auto run = runs.find(runId);
        if (run == runs.end())
                return;
        if (result == WindowControlClient::Result::Success) {
                run->registered = true;
                reconcilePresentation();
                return;
        }
        stopApplication(runId, QStringLiteral("Could not register application window"));
}

void WindowController::activationFinished(
        quint32 serial, quint64 runId, WindowControlClient::Result result)
{
        if (result == WindowControlClient::Result::Success && canLaunchApplications()
            && serial > lastPresentationSerial) {
                lastPresentationSerial = serial;
                activeRun = runId;
                if (runId && serial == presentationSerial && serial == measuredSerial
                    && responseTimer.isValid() && runId == desiredRun()) {
                        const auto elapsedUs = responseTimer.nsecsElapsed() / 1000;
                        responseTimer.invalidate();
                        qInfo().noquote() << QStringLiteral(
                                "MOSAIC_RESPONSE app=%1 run=%2 serial=%3 elapsed_us=%4")
                                .arg(measuredApplication)
                                .arg(runId)
                                .arg(serial)
                                .arg(elapsedUs);
                }
                emit stateChanged();
        }
        if (serial != presentationSerial)
                return;
        presentationSerial = 0;
        presentationRun = 0;
        if (!canLaunchApplications())
                return;
        if (result == WindowControlClient::Result::Success) {
                reconcilePresentation();
                return;
        }
        if (!runId) {
                fail(QStringLiteral("Could not activate shell"));
                return;
        }
        const auto run = runs.find(runId);
        if (run == runs.end()) {
                reconcilePresentation();
                return;
        }
        stopApplication(runId, QStringLiteral("Could not show application window"));
        activateShell(true);
}

void WindowController::fail(const QString &message)
{
        responseTimer.invalidate();
        qWarning().noquote() << "Window control:" << message;
        if (mode == WindowControlClient::Mode::Failed)
                return;
        mode = WindowControlClient::Mode::Failed;
        for (const auto runId : runs.keys())
                cancelWindowTimeout(runId);
        pendingSerial = 0;
        lockConfirmed = false;
        session.setUnlockConfirmationRequired(true);
        session.lock(QStringLiteral("Display session unavailable"));
        applicationRequests.clear();
        client.releaseControl();
        emit stateChanged();
        emit recoveryRequested();
}
