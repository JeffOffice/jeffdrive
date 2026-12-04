#include "testmain.h"

#include "singleinstance.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QSignalSpy>
#include <QTest>
#include <QThread>

#include <atomic>

using jd::SingleInstance;

class SingleInstanceTests : public QObject {
    Q_OBJECT
    static QString key(const char *what) { return QStringLiteral("jeffdrive-test-%1-%2").arg(QCoreApplication::applicationPid()).arg(QLatin1String(what)); }

    // start() of a second copy waits for the first's answer, so (as in two programs) it runs on its own thread while this one keeps the
    // first copy's event loop going.
    static bool startOnAnotherThread(SingleInstance &s)
    {
        std::atomic<bool> done(false);
        bool first = true;
        QThread *t = QThread::create([&] { first = s.start(); done = true; });
        t->start();
        QElapsedTimer clock;
        clock.start();
        while (!done && clock.elapsed() < 20000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        t->wait();
        delete t;
        return first;
    }

    static SingleInstance::Outcome runOnAnotherThread(SingleInstance &s)
    {
        std::atomic<bool> done(false);
        SingleInstance::Outcome out = SingleInstance::BecameFirst;
        QThread *t = QThread::create([&] { out = s.run(); done = true; });
        t->start();
        QElapsedTimer clock;
        clock.start();
        while (!done && clock.elapsed() < 20000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        t->wait();
        delete t;
        return out;
    }

private Q_SLOTS:
    void theSecondStartAsksTheFirstToShowItsWindowAndEnds()
    {
        SingleInstance first(key("a"));
        QVERIFY(first.start());
        QSignalSpy shown(&first, &SingleInstance::showRequested);
        SingleInstance second(key("a"));
        QVERIFY(!startOnAnotherThread(second));
        QVERIFY(second.answered());   // (it ended only once the first said it heard)
        QCOMPARE(shown.count(), 1);
        SingleInstance third(key("a"));
        QVERIFY(!startOnAnotherThread(third));
        QVERIFY(third.answered());
        QCOMPARE(shown.count(), 2);
    }
    void aFirstCopyThatNeverAnswersMakesTheSecondEndWithinTheBound()
    {
        QLocalServer silent;   // (a hung first copy: it takes the connection and says nothing)
        QVERIFY(silent.listen(key("d")));
        SingleInstance second(key("d"));
        second.setAnswerWait(300);
        QElapsedTimer clock;
        clock.start();
        QVERIFY(!startOnAnotherThread(second));
        QVERIFY(!second.answered());
        QVERIFY2(clock.elapsed() < 5000, qPrintable(QString::number(clock.elapsed())));
    }
    void aFirstCopyThatNeverAnswersIsReportedAsNotAnswering()
    {
        QLocalServer silent;   // (it accepts the connection and never answers)
        QVERIFY(silent.listen(key("na")));
        SingleInstance second(key("na"));
        second.setAnswerWait(300);
        QCOMPARE(runOnAnotherThread(second), SingleInstance::FirstNotAnswering);
        QVERIFY(!second.answered());
    }
    void aFirstCopyThatAnswersIsReportedAsHandedOff()
    {
        SingleInstance first(key("ho"));
        QCOMPARE(first.run(), SingleInstance::BecameFirst);
        SingleInstance second(key("ho"));
        QCOMPARE(runOnAnotherThread(second), SingleInstance::HandedOff);
    }
    void aNameLeftByACrashedCopyIsTakenOver()
    {
        // (On Unix a crashed copy leaves its socket file: nothing accepts on it. On Windows a pipe goes with its owner, so there is only the
        // closed server.)
        QLocalServer crashed;
        QVERIFY(crashed.listen(key("st")));
        const QString path = crashed.fullServerName();
        crashed.close();
#ifndef Q_OS_WIN
        QFile leftover(path);
        QVERIFY(leftover.open(QIODevice::WriteOnly));
        leftover.close();
#endif
        SingleInstance first(key("st"));
        QCOMPARE(first.run(), SingleInstance::BecameFirst);
    }
    void aRequestThatArrivedAndWasClosedBeforeTheFirstLookedIsStillHeard()
    {
        SingleInstance first(key("e"));
        QVERIFY(first.start());
        QSignalSpy shown(&first, &SingleInstance::showRequested);
        QLocalSocket client;
        client.connectToServer(key("e"));
        QVERIFY(client.waitForConnected(1000));
        client.write("show\n");
        // (Not asserted: on Windows a local socket's wait can report false when the write finished at once, or when the pipe is already
        // taken; what matters is that the request is heard, below.)
        client.waitForBytesWritten(1000);
        client.disconnectFromServer();   // (the first's event loop has not run since the connection)
        QTRY_COMPARE(shown.count(), 1);
    }
    void aClientThatSendsJunkIsDroppedAndTheNextRequestStillWorks()
    {
        SingleInstance first(key("f"));
        QVERIFY(first.start());
        QSignalSpy shown(&first, &SingleInstance::showRequested);
        QLocalSocket junk;
        junk.connectToServer(key("f"));
        QVERIFY(junk.waitForConnected(1000));
        junk.write("hello\n");
        junk.waitForBytesWritten(1000);   // (not asserted: the first may close the pipe as soon as it reads the junk)
        QTRY_COMPARE(junk.state(), QLocalSocket::UnconnectedState);   // (the first closed it)
        QLocalSocket longer;   // (more than 64 bytes is not the request, even with the word in it)
        longer.connectToServer(key("f"));
        QVERIFY(longer.waitForConnected(1000));
        longer.write("show" + QByteArray(100, 'x'));
        longer.waitForBytesWritten(1000);
        QTRY_COMPARE(longer.state(), QLocalSocket::UnconnectedState);
        QCOMPARE(shown.count(), 0);
        SingleInstance second(key("f"));
        QVERIFY(!startOnAnotherThread(second));
        QVERIFY(second.answered());
        QCOMPARE(shown.count(), 1);
    }
    void aRequestSentInTwoPartsIsStillHeard()
    {
        SingleInstance first(key("h"));
        QVERIFY(first.start());
        QSignalSpy shown(&first, &SingleInstance::showRequested);
        QLocalSocket client;
        client.connectToServer(key("h"));
        QVERIFY(client.waitForConnected(1000));
        client.write("sh");
        client.flush();
        client.waitForBytesWritten(1000);
        QTest::qWait(100);   // (the first reads the first part before the rest is sent)
        QCOMPARE(client.state(), QLocalSocket::ConnectedState);
        QCOMPARE(shown.count(), 0);
        client.write("ow\n");
        client.flush();
        client.waitForBytesWritten(1000);
        QTRY_COMPARE(shown.count(), 1);
        QTRY_VERIFY(client.bytesAvailable() > 0 || client.state() == QLocalSocket::UnconnectedState);
        QVERIFY(client.readAll().contains("ok"));
    }
    void aFirstPartThatIsNotTheStartOfTheRequestEndsTheConnection()
    {
        SingleInstance first(key("i"));
        QVERIFY(first.start());
        QSignalSpy shown(&first, &SingleInstance::showRequested);
        QLocalSocket client;
        client.connectToServer(key("i"));
        QVERIFY(client.waitForConnected(1000));
        client.write("sh");
        client.flush();
        client.waitForBytesWritten(1000);
        QTest::qWait(100);
        client.write("xx\n");
        client.flush();
        client.waitForBytesWritten(1000);
        QTRY_COMPARE(client.state(), QLocalSocket::UnconnectedState);
        QCOMPARE(shown.count(), 0);
    }
    void aRequestWaitingWhenTheTimerFiresIsHeardFirst()
    {
        SingleInstance first(key("j"));
        first.setConnectionTimeout(1);
        QVERIFY(first.start());
        QSignalSpy shown(&first, &SingleInstance::showRequested);
        QLocalSocket client;
        client.connectToServer(key("j"));
        QVERIFY(client.waitForConnected(1000));
        client.write("show\n");
        client.flush();
        client.waitForBytesWritten(1000);
        QThread::msleep(50);   // (the first's loop is stalled until now: the timer is due as soon as it starts, with the request waiting)
        QTRY_COMPARE(shown.count(), 1);
    }
    void aClientThatSaysNothingIsClosedAfterTheTimeout()
    {
        SingleInstance first(key("g"));
        first.setConnectionTimeout(200);
        QVERIFY(first.start());
        QLocalSocket quiet;
        quiet.connectToServer(key("g"));
        QVERIFY(quiet.waitForConnected(1000));
        QElapsedTimer clock;
        clock.start();
        QTRY_COMPARE_WITH_TIMEOUT(quiet.state(), QLocalSocket::UnconnectedState, 3000);
        QVERIFY2(clock.elapsed() < 2000, qPrintable(QString::number(clock.elapsed())));
    }
    void differentKeysDoNotMeet()
    {
        SingleInstance one(key("b1")), two(key("b2"));
        QVERIFY(one.start());
        QVERIFY(two.start());
    }
    void aStartAfterTheFirstEndedIsTheFirstAgain()
    {
        {
            SingleInstance first(key("c"));
            QVERIFY(first.start());
        }
        SingleInstance again(key("c"));
        QVERIFY(again.start());
    }
    void theNotRespondingMessageIsTheApprovedSentence()
    {
        QCOMPARE(SingleInstance::notRespondingText(),
                 QStringLiteral("JeffDrive is already running but is not responding. Close it or restart your computer, and then start JeffDrive again."));
    }
    void theKeyIsOnePerUser()
    {
        QVERIFY(SingleInstance::defaultKey().startsWith("jeffdrive-"));
        QCOMPARE(SingleInstance::defaultKey(), SingleInstance::defaultKey());
    }
};

JD_TEST(SingleInstanceTests);
#include "singleinstance_test.moc"
