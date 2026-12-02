#pragma once
// The logic under the setup screens, with no screens: the seven steps (Start, Storage, Test, Encryption, Recovery key,
// Folder, Done) as a state machine, and everything each step decides. A screen reads the state, calls the setters, and
// presses back(), next(), and cancel(); it holds no rule of its own. Slow work (the network, the deliberately slow
// passphrase key) runs on threads of the model's own, and the answers come back on this object's thread.
//
// Until finish, nothing is written anywhere: no setting, no secret, no object in the bucket. The recovery key is made in
// memory, and the drive's key object goes to the bucket only when the last step is pressed.

#include "bucketoutcome.h"
#include "crypto.h"
#include "driveconfig.h"
#include "secretstore.h"
#include "storagepresets.h"
#include "store.h"

#include <QList>
#include <QObject>
#include <QSettings>
#include <QString>
#include <QStringList>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace jd {

enum class SetupStep { Start, Storage, Test, Encryption, RecoveryKey, Folder, Done };
enum class SetupIntent { None, NewDrive, ExistingDrive };
// Which system's folder rules apply (tests give one besides the running system's).
enum class SystemKind { Linux, Mac, Windows };
// True when `path` (where a folder really is: links already followed) is a folder the system keeps for itself.
bool isSystemFolderOn(const QString &path, SystemKind kind);
// Ready: it can be used now. Locked: it is there and will ask the person to unlock it when the keys are kept (it is not asked
// before then). NoStore: there is none. Denied: it refused. Other: it could not be told.
enum class PasswordStore { Checking, Ready, NoStore, Denied, Other, Locked };
// What the bucket holds, found out after the test.
enum class BucketHolds { Unknown, Nothing, OtherFiles, PlainDrive, EncryptedDrive };
// What saving the recovery key to a file came to.
enum class SaveResult { Saved, InsideDriveFolder, Exists, Failed };
enum class PassphraseStrength { Empty, TooShort, Weak, Good, Strong };

struct PassphraseCheck {
    PassphraseStrength strength = PassphraseStrength::Empty;
    QString hint;               // "Strong. Four or more unrelated words work well." and its kin
    bool matches = false;       // typed twice, the same
    QString mismatch;           // when the second one is not empty and differs
    bool acceptable = false;    // long enough, and typed twice
};

struct FolderCheck {
    bool ok = false;
    QString problem;            // when not ok
    QString note;               // when ok and the folder already holds files: what will happen to them
};

class SetupModel : public QObject {
    Q_OBJECT
public:
    struct Services {
        std::shared_ptr<SecretStore> secrets;   // the password store (required)
        QSettings *settings = nullptr;          // where the drive's settings go at the end (required, not owned)
        QString stateFolder;                    // this computer's record of the drive; DriveConfig::defaultStateFolder() when empty
        QString homeFolder;                     // the person's home folder; QDir::homePath() when empty
        QString hostName;                       // the computer's own name; the system's when empty
        QStringList otherDriveFolders;          // folders of drives this computer already syncs
        PassphraseParams passphraseParams;      // the cost of the passphrase key (the default is the real one)
        // The store a config names (default: jd::makeStore).
        std::function<std::unique_ptr<ObjectStore>(const DriveConfig &, QString *)> makeStore;
        // The bucket test (default: BucketCheck::run). Called on a thread of the model's; `cancelled` goes true on cancel.
        std::function<BucketOutcome(const BucketRequest &, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled)> check;
        // Called once everything is saved (the program starts the drive here, from the settings and the password store: no
        // secret is passed on).
        std::function<void()> startDrive;
        // Called, on the thread that does it, as each slow piece of work starts ("probe", "check", "derive", "unlock",
        // "finish"). For tests that the window's thread is never the one.
        std::function<void(const char *what)> trace;
        // How long one call to the password store or the bucket may take while finishing (a call that stalls is given up on),
        // and how long cancel or the destructor waits for the finish to take its work back. In milliseconds.
        int callLimitMs = 30000;
        int cancelGraceMs = 5000;
        // Set up again, for the drive the settings already name, whose keys are gone from the password store: only the keys are
        // typed again, and finishing stores them (the settings, the folder, and the bucket are not touched).
        bool reenterKeys = false;
        bool trayAvailable = true;              // the closing sentence points to the tray only when there is one
    };
    explicit SetupModel(Services services, QObject *parent = nullptr);
    ~SetupModel() override;   // cancels what runs and waits for it

    // ---- where it is
    SetupStep step() const { return m_step; }
    static QList<SetupStep> allSteps();              // the seven, as the list down the left shows them
    bool stepApplies(SetupStep s) const;             // the Recovery key step is for a new encrypted drive only
    bool canGoBack() const;
    bool canContinue() const;                        // the Continue (or Test This Bucket, or Finish) button is enabled
    bool busy() const { return m_busy > 0 || m_testRunning; }   // work the person is waiting for
    QString problem() const;                         // the one sentence about what stopped the person here ("" for none)
    void back();
    void next();
    void cancel();                                   // ends the setup; nothing was written
    bool cancelled() const { return m_cancelled.load(); }
    // This computer already has a drive: setup does not begin (problem() says so; one drive per computer)
    bool computerHasDrive() const { return m_hasDrive; }
    // Only the keys of the drive this computer already has are asked for (see Services::reenterKeys)
    bool reenteringKeys() const { return m_reenter; }
    DriveConfig existingDrive() const { return m_existing; }   // what the settings say (never a secret)
    static QString keysMissingSentence();            // "JeffDrive cannot find this drive's keys in this computer's password store."
    bool finishing() const { return m_finishing; }
    bool continueFinishes() const;                   // the Continue button ends the setup here (it is labeled Finish)
    bool completed() const { return m_done; }        // everything is saved (the Done step follows)

    // ---- Start
    SetupIntent intent() const { return m_intent; }
    void setIntent(SetupIntent intent);
    PasswordStore passwordStore() const { return m_passwordStore; }
    void recheckPasswordStore();                     // asks the store again (off the window thread; the answer comes as passwordStoreChecked)

    // ---- Storage
    Service service() const { return m_service; }
    void setService(Service service);
    StorageInput input() const { return m_input; }
    void setInput(const StorageInput &input);
    StorageCheck storageCheck() const;               // what is wrong with the boxes now
    QStringList storageProblemLines() const;         // the sentences to show: a box that is still empty only keeps Continue off

    // ---- Test
    bool testRunning() const { return m_testRunning; }
    bool testDone() const { return m_testDone; }
    BucketOutcome testOutcome() const { return m_outcome; }
    QList<BucketRow> testRows() const;               // the Test screen's rows, with the bucket's own row last
    QString testHeading() const;                     // the Test screen's headline ("" before a test is done): says so when the bucket cannot be used for this drive
    QString testSummary() const;                     // the sentence under the Test screen's headline: what a good test did ("" for none)
    BucketHolds bucketHolds() const { return m_holds; }
    bool joiningExisting() const { return m_joining; }   // the bucket holds a drive: this computer is added to it
    QString notice() const { return m_notice; }          // a sentence that goes with the choice above ("" for none)
    void retryTest();
    bool canRetryTest() const;                           // a test that ended and cannot be gone on from
    QString testAdvice() const;                          // the service's advice, once the test passed ("" for none)
    // Another computer made the drive while this one finished: the way on is to join it
    bool canJoinInstead() const { return m_joinOffered; }
    void joinInstead();

    // ---- Encryption
    bool encryptionOn() const { return m_encryptionOn; }
    void setEncryptionOn(bool on);                   // off: "Set up without encryption"
    static QString noEncryptionWarning();
    QString passphrase() const { return m_passphrase; }
    void setPassphrase(const QString &p);
    void setPassphraseAgain(const QString &p);
    PassphraseCheck passphraseCheck() const;
    // an existing encrypted drive: the passphrase above, or "I forgot it; use my recovery key"
    bool usingRecoveryKey() const { return m_useRecovery; }
    void setUsingRecoveryKey(bool on);
    void setRecoveryKeyEntry(const QString &text);

    // ---- Recovery key (a new encrypted drive)
    QString recoveryKey() const { return m_recoveryText; }      // "XXXX-XXXX-...", 54 characters in groups of four
    QStringList recoveryKeyLines() const;                       // the same in two lines
    QString recoveryKeyDocument() const;                        // what is saved and printed: the key and what it is for
    QString recoveryKeyFileName() const { return QStringLiteral("JeffDrive recovery key.txt"); }
    void requestSaveRecoveryKey() { Q_EMIT saveRecoveryKeyRequested(recoveryKeyFileName(), recoveryKeyDocument()); }
    void requestPrintRecoveryKey() { Q_EMIT printRecoveryKeyRequested(recoveryKeyDocument()); }
    void requestCopyRecoveryKey() { Q_EMIT copyRecoveryKeyRequested(m_recoveryText); }
    // Writes the document (for the screen's file dialog); counts as saved. Saved only when the file is new (or `replace`), is made
    // readable by this person only, and is not inside the chosen drive folder (it would sync into the bucket); problem() says why not.
    SaveResult saveRecoveryKeyTo(const QString &path, bool replace = false);
    void recoveryKeyPrinted() { markRecoveryKeyUsed(); }        // the screen did print it
    void recoveryKeyCopied() { markRecoveryKeyUsed(); }         // the screen did copy it
    bool recoveryKeyUsed() const { return m_recoveryUsed; }
    void setRecoveryKeyConfirmed(bool kept);                    // "I have printed or saved my recovery key"
    bool recoveryKeyConfirmed() const { return m_recoveryConfirmed; }

    // ---- Folder
    QString defaultFolder() const;
    QString folder() const { return m_folder; }
    void setFolder(const QString &folder);
    FolderCheck folderCheck() const;
    QString computerName() const { return m_computerName; }
    void setComputerName(const QString &name);
    static QString defaultComputerName(const QString &hostName);

    // ---- Done
    DriveConfig result() const { return m_result; }
    QString closingSentence() const;                 // what the last page says; it points to the tray only when there is one

Q_SIGNALS:
    void changed();                              // anything a screen shows may have changed
    void stepChanged(jd::SetupStep step);
    void testProgress(int done, int total);
    void saveRecoveryKeyRequested(const QString &fileName, const QString &contents);
    void printRecoveryKeyRequested(const QString &contents);
    void copyRecoveryKeyRequested(const QString &text);
    void passwordStoreChecked(jd::PasswordStore state);
    void finished();                             // everything is saved; result() says what, with no secret in it
    void cancelledSetup();

private:
    struct Job;
    struct Alive;
    void probePasswordStore();
    void invalidateCheck();
    void clearSecrets();
    void goTo(SetupStep s);
    SetupStep previousStep() const;
    SetupStep nextStep() const;
    void setProblem(const QString &p);
    void markRecoveryKeyUsed();
    void startTest();
    void startUnlock();
    void startDerive();
    void startFinish();
    bool writeSettings(const DriveConfig &config);
    void run(std::function<void()> work);
    void post(std::function<void()> deliver);
    static void postVia(const std::shared_ptr<Alive> &alive, std::function<void()> deliver);
    DriveConfig draftConfig() const;
    QString prefixInUse() const { return m_prefix; }

    Services m_s;
    bool m_reenter = false;
    DriveConfig m_existing;
    SetupStep m_step = SetupStep::Start;
    SetupIntent m_intent = SetupIntent::None;
    PasswordStore m_passwordStore = PasswordStore::Checking;
    QString m_problem;
    std::atomic<bool> m_cancelled{false};
    bool m_done = false, m_hasDrive = false, m_joinOffered = false, m_finishing = false;
    int m_inputGeneration = 0, m_probeGeneration = 0;
    std::shared_ptr<Alive> m_alive;
    QString m_recoveryPath;
    int m_busy = 0;
    std::atomic<bool> m_cancelFlag{false};

    Service m_service = Service::CloudflareR2;
    StorageInput m_input;

    bool m_testRunning = false, m_testDone = false;
    std::shared_ptr<std::atomic<bool>> m_testFlag;   // tells the test that runs now to stop
    bool m_wrongDrive = false;                        // the test found a drive that is not the one this computer syncs (keys entered again)
    bool m_testValid = false;                         // the test's answer fits what is typed
    BucketOutcome m_outcome;
    BucketHolds m_holds = BucketHolds::Unknown;
    bool m_joining = false;
    QString m_notice, m_prefix;
    int m_testGeneration = 0;

    bool m_encryptionOn = true;
    QString m_passphrase, m_passphraseAgain, m_recoveryEntry;
    bool m_useRecovery = false;
    // what the unlock or the derivation made, held in memory until finish
    std::shared_ptr<void> m_secretHold;
    QString m_recoveryText;
    bool m_recoveryUsed = false, m_recoveryConfirmed = false;

    QString m_folder, m_computerName;
    bool m_folderSet = false, m_nameSet = false;
    DriveConfig m_result;

    std::mutex m_threadsLock;
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Worker> m_threads;
    std::shared_ptr<const Services> m_shared;   // what the model's threads use of the services (a copy that outlives the model)
    std::thread m_finishThread;
};

} // namespace jd

Q_DECLARE_METATYPE(jd::DriveConfig)
Q_DECLARE_METATYPE(jd::SetupStep)
Q_DECLARE_METATYPE(jd::PasswordStore)
