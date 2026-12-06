#include "sharepage.h"

#include "pagekit.h"

#include "app/icons.h"
#include "app/plaintext.h"

#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::SharePage", text); }

QPushButton *makeButton(QWidget *parent, const char *name, const QString &text, const QString &accessible, bool primary = false)
{
    auto *b = new QPushButton(text, parent);
    b->setObjectName(QLatin1String(name));
    b->setAccessibleName(accessible);
    b->setAutoDefault(false);
    if (primary) b->setProperty("primary", true);
    return b;
}

}   // namespace

SharePage::SharePage(QWidget *parent) : QWidget(parent)
{
    onWindowColor(this);
    setFocusPolicy(Qt::NoFocus);
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(32, 28, 32, 28);
    v->setSpacing(10);
    v->addWidget(titleLabel(say("Share Links"), this, 20));

    m_intro = plainLabel(say("Send someone a link to a file in your JeffDrive folder."), this, "shareIntro");
    addMuted(m_intro);
    v->addWidget(m_intro);
    m_notConnected = plainLabel(ShareModel::problemSentence(ShareProblemKind::NotConnected), this, "notConnected");
    v->addWidget(m_notConnected);

    auto *top = new QHBoxLayout;
    top->setSpacing(10);
    m_share = makeButton(this, "shareFile", say("Share a File"), say("Share a File"), true);
    m_refresh = makeButton(this, "refreshShares", say("Refresh"), say("Refresh the list of links"));
    top->addWidget(m_share);
    top->addWidget(m_refresh);
    top->addStretch(1);
    v->addLayout(top);

    // The panel after a file is chosen
    m_createCard = new Card(this);
    m_createCard->setObjectName(QStringLiteral("createCard"));
    auto *cv = new QVBoxLayout(m_createCard);
    cv->setContentsMargins(14, 12, 14, 12);
    cv->setSpacing(8);
    m_createName = new ElidedLabel(m_createCard);
    m_createName->setObjectName(QStringLiteral("createFileName"));
    QFont bold = m_createName->font();
    bold.setWeight(QFont::DemiBold);
    m_createName->setFont(bold);
    m_lifetimeLabel = plainLabel(say("Link expires in"), m_createCard, "lifetimeLabel");
    m_lifetimeLabel->setWordWrap(false);
    m_lifetimeBox = new QComboBox(m_createCard);
    m_lifetimeBox->setObjectName(QStringLiteral("lifetimeBox"));
    m_lifetimeBox->setAccessibleName(say("How long until the link expires"));
    for (const ShareLifetime l : ShareModel::lifetimes()) m_lifetimeBox->addItem(ShareModel::lifetimeLabel(l), int(l));
    auto *lifeRow = new QHBoxLayout;
    lifeRow->setSpacing(10);
    lifeRow->addWidget(m_lifetimeLabel);
    lifeRow->addWidget(m_lifetimeBox);
    lifeRow->addStretch(1);
    m_warning = plainLabel(QCoreApplication::translate("jd::SharePage",
                               "Anyone who has the link can open this file until the link expires. The shared copy is not encrypted. Your other files stay encrypted."),
                           m_createCard, "shareWarning");
    QFont wf = m_warning->font();
    wf.setWeight(QFont::DemiBold);
    m_warning->setFont(wf);
    m_createProblem = plainLabel(QString(), m_createCard, "createProblem");
    addDanger(m_createProblem);
    m_createProblem->hide();
    m_cancelCreate = makeButton(m_createCard, "cancelCreate", say("Cancel"), say("Cancel"));
    m_create = makeButton(m_createCard, "createLink", say("Create Link"), say("Create Link"), true);
    m_create->setDefault(true);
    auto *cb = new QHBoxLayout;
    cb->addStretch(1);
    cb->addWidget(m_cancelCreate);
    cb->addWidget(m_create);
    cv->addWidget(m_createName);
    cv->addLayout(lifeRow);
    cv->addWidget(m_warning);
    cv->addWidget(m_createProblem);
    cv->addLayout(cb);
    v->addWidget(m_createCard);

    // The file going up
    m_progressCard = new Card(this);
    m_progressCard->setObjectName(QStringLiteral("progressCard"));
    auto *pv = new QVBoxLayout(m_progressCard);
    pv->setContentsMargins(14, 12, 14, 12);
    pv->setSpacing(6);
    m_headline = plainLabel(say("Generating the link…"), m_progressCard, "shareHeadline");
    m_headline->setFont(bold);
    m_bar = new QProgressBar(m_progressCard);
    m_bar->setObjectName(QStringLiteral("shareProgress"));
    m_bar->setAccessibleName(say("Generating the link…"));
    m_bar->setTextVisible(false);
    m_bar->setFixedHeight(8);
    m_bar->setRange(0, 0);
    m_sendName = new ElidedLabel(m_progressCard);
    m_sendName->setObjectName(QStringLiteral("sendFileName"));
    m_cancelShare = makeButton(m_progressCard, "cancelShare", say("Cancel"), say("Cancel"));
    auto *sb = new QHBoxLayout;
    sb->addStretch(1);
    sb->addWidget(m_cancelShare);
    pv->addWidget(m_headline);
    pv->addWidget(m_bar);
    pv->addWidget(m_sendName);
    pv->addLayout(sb);
    v->addWidget(m_progressCard);

    // The link
    m_readyCard = new Card(this);
    m_readyCard->setObjectName(QStringLiteral("readyCard"));
    auto *rv = new QVBoxLayout(m_readyCard);
    rv->setContentsMargins(14, 12, 14, 12);
    rv->setSpacing(6);
    m_readyHead = plainLabel(say("Your link is ready."), m_readyCard, "readyHeadline");
    m_readyHead->setFont(bold);
    m_readyName = new ElidedLabel(m_readyCard);
    m_readyName->setObjectName(QStringLiteral("readyFileName"));
    m_readyExpires = plainLabel(QString(), m_readyCard, "readyExpires");
    addMuted(m_readyExpires);
    m_linkField = new QLineEdit(m_readyCard);
    m_linkField->setObjectName(QStringLiteral("shareLink"));
    m_linkField->setReadOnly(true);
    m_linkField->setAccessibleName(say("Your link"));
    m_copied = plainLabel(QString(), m_readyCard, "readyCopied");
    addMuted(m_copied);
    m_copied->hide();
    m_done = makeButton(m_readyCard, "doneShare", say("Done"), say("Done"));
    m_copyReady = makeButton(m_readyCard, "copyReadyLink", say("Copy Link"), say("Copy Link"), true);
    auto *rb = new QHBoxLayout;
    rb->addStretch(1);
    rb->addWidget(m_done);
    rb->addWidget(m_copyReady);
    rv->addWidget(m_readyHead);
    rv->addWidget(m_readyName);
    rv->addWidget(m_readyExpires);
    rv->addWidget(m_linkField);
    rv->addWidget(m_copied);
    rv->addLayout(rb);
    v->addWidget(m_readyCard);

    // The list
    m_listHeading = sectionHeading(say("Shared files"), this, "linksHeading");
    v->addWidget(m_listHeading);
    m_note = plainLabel(QString(), this, "listNote");
    addMuted(m_note);
    m_message = plainLabel(QString(), this, "listMessage");
    addMuted(m_message);
    m_message->hide();
    m_listProblem = plainLabel(QString(), this, "listProblem");
    addDanger(m_listProblem);
    m_listProblem->hide();
    m_empty = plainLabel(say("You are not sharing any files."), this, "emptyList");
    addMuted(m_empty);
    m_loading = plainLabel(say("Loading your shared files…"), this, "loadingList");
    addMuted(m_loading);
    m_rowsCard = new Card(this);
    m_rowsCard->setObjectName(QStringLiteral("rowsCard"));
    m_rowsLayout = new QVBoxLayout(m_rowsCard);
    m_rowsLayout->setContentsMargins(0, 0, 0, 0);
    m_rowsLayout->setSpacing(0);
    v->addWidget(m_note);
    v->addWidget(m_message);
    v->addWidget(m_listProblem);
    v->addWidget(m_empty);
    v->addWidget(m_loading);
    v->addWidget(m_rowsCard);
    v->addStretch(1);

    setTabOrder(m_share, m_refresh);
    setTabOrder(m_refresh, m_lifetimeBox);
    setTabOrder(m_lifetimeBox, m_cancelCreate);
    setTabOrder(m_cancelCreate, m_create);
    setTabOrder(m_create, m_cancelShare);
    setTabOrder(m_cancelShare, m_linkField);
    setTabOrder(m_linkField, m_done);
    setTabOrder(m_done, m_copyReady);

    connect(m_share, &QPushButton::clicked, this, [this] { startShare(); });
    connect(m_refresh, &QPushButton::clicked, this, [this] {
        if (m_flow->model()) m_flow->model()->refresh();
    });
    connect(m_create, &QPushButton::clicked, this, [this] { createLink(); });
    connect(m_cancelCreate, &QPushButton::clicked, this, [this] { m_flow->cancelCreate(); });
    connect(m_cancelShare, &QPushButton::clicked, this, [this] {
        if (!m_flow->model()) return;
        m_cancelShare->setEnabled(false);
        m_flow->model()->cancelShare();
    });
    connect(m_copyReady, &QPushButton::clicked, this, [this] {
        copyToClipboard(m_flow->state().ready.link);
        m_flow->noteCopied();
    });
    connect(m_done, &QPushButton::clicked, this, [this] { m_flow->done(); });
    connect(m_lifetimeBox, &QComboBox::currentIndexChanged, this, [this](int i) {
        if (i >= 0 && !m_applying) m_flow->setLifetime(ShareLifetime(m_lifetimeBox->itemData(i).toInt()));
    });
    m_built = true;
    m_ownFlow = new ShareFlow(this);
    setFlow(m_ownFlow);
}

SharePage::~SharePage()
{
    m_built = false;
}

void SharePage::addMuted(QLabel *l)
{
    setColor(l, jp::uiMuted());
    m_muted << l;
}

void SharePage::addDanger(QLabel *l)
{
    setColor(l, jp::uiDanger());
    m_danger << l;
}

void SharePage::recolor()
{
    onWindowColor(this);
    recolorParts();
}

void SharePage::recolorParts()
{
    for (QLabel *l : m_muted) setColor(l, jp::uiMuted());
    for (QLabel *l : m_danger) setColor(l, jp::uiDanger());
    for (const RowWidgets &r : m_rows) setColor(r.expires, jp::uiMuted());
    for (QWidget *w : m_separators) {
        QPalette pal = w->palette();
        pal.setColor(QPalette::Window, jp::uiLine());
        w->setPalette(pal);
    }
}

void SharePage::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) {
        if (m_applying || !m_built) return;
        m_applying = true;
        recolor();
        m_applying = false;
    }
}

void SharePage::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Escape && step() == Step::Create) {
        m_flow->cancelCreate();
        e->accept();
        return;
    }
    if (e->key() == Qt::Key_Escape && step() == Step::Ready) {   // (Done)
        m_flow->done();
        e->accept();
        return;
    }
    QWidget::keyPressEvent(e);
}

void SharePage::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    // (a page made again in the middle of a flow: its first focus is made here, where the page is in its window)
    if (m_shownStep != Step::Idle && !(window()->focusWidget() && isAncestorOf(window()->focusWidget()))) focusStep(m_shownStep);
    openQuestion();   // (a question that was open when the page before this one was left)
}

void SharePage::setFlow(ShareFlow *flow)
{
    if (m_flow) disconnect(m_flow, nullptr, this, nullptr);
    m_flow = flow ? flow : m_ownFlow.data();
    connect(m_flow, &ShareFlow::changed, this, [this] { apply(); });
    connect(m_flow, &ShareFlow::modelReplaced, this, [this] { bindModel(); });
    bindModel();
    if (isVisible()) openQuestion();
}

void SharePage::setModel(ShareModel *model) { m_flow->setModel(model); }

void SharePage::bindModel()
{
    if (m_bound) disconnect(m_bound, nullptr, this, nullptr);
    if (m_question) m_question->close();   // (a question about a row of the old list)
    ShareModel *model = m_flow->model();
    m_bound = model;
    if (model) {
        connect(model, &ShareModel::sharingChanged, this, [this] { apply(); });
        connect(model, &ShareModel::rowsChanged, this, [this] { syncRows(); });
        connect(model, &ShareModel::loadingChanged, this, [this] { syncList(); });
        model->refresh();
    }
    apply();
    syncRows();
}

QString SharePage::pickerTitle() { return say("Choose a File to Share"); }

void SharePage::setDriveFolder(const QString &folder) { m_driveFolder = QDir::cleanPath(folder); }

// Shows what the flow and the model say. Keyboard focus moves only when the step changes (a person's own place is never taken).
void SharePage::apply()
{
    if (!m_built || !m_flow) return;
    ShareModel *model = m_flow->model();
    const ShareFlow::State &s = m_flow->state();
    const bool on = model;
    const bool busy = on && model->sharing();
    const Step step = on ? s.step : Step::Idle;
    const bool entered = step != m_shownStep;
    m_shownStep = step;
    m_notConnected->setVisible(!on);
    m_intro->setVisible(on);
    m_share->setEnabled(on && !busy);
    m_refresh->setVisible(on);
    m_refresh->setEnabled(on && !model->loading());
    m_listHeading->setVisible(on);
    m_createCard->setVisible(step == Step::Create);
    m_progressCard->setVisible(step == Step::Sending);
    m_readyCard->setVisible(step == Step::Ready);
    if (step == Step::Create) {
        m_createName->setFullText(QFileInfo(s.path).fileName());
        m_create->setEnabled(!s.path.isEmpty());   // (nothing to send without a file)
        const int i = m_lifetimeBox->findData(int(s.lifetime));
        if (i >= 0 && i != m_lifetimeBox->currentIndex()) {
            const QSignalBlocker block(m_lifetimeBox);
            m_lifetimeBox->setCurrentIndex(i);
        }
        m_createProblem->setText(s.createProblem);
    }
    m_createProblem->setVisible(step == Step::Create && !s.createProblem.isEmpty());
    if (step == Step::Sending) {
        m_sendName->setFullText(QFileInfo(s.path).fileName());
        if (entered) m_cancelShare->setEnabled(true);
        if (s.progress.total > 0) {
            m_bar->setRange(0, 1000);
            m_bar->setValue(int(qBound<qint64>(0, s.progress.sent * 1000 / s.progress.total, qint64(1000))));
        } else {
            m_bar->setRange(0, 0);
        }
    }
    if (step == Step::Ready) {
        m_linkField->setText(s.ready.link);
        m_linkField->setCursorPosition(0);
        m_readyName->setFullText(s.ready.name);
        m_readyExpires->setText(ShareModel::expiresText(s.ready.expiry, model->serviceTime()));   // (from the link's own time, not the choice)
    } else {
        m_linkField->clear();
    }
    m_copied->setText(say("Link copied to the clipboard."));
    m_copied->setVisible(step == Step::Ready && s.copied);
    m_message->setText(s.message);
    m_message->setVisible(!s.message.isEmpty());
    m_listProblem->setText(s.listProblem);
    m_listProblem->setVisible(!s.listProblem.isEmpty());
    syncList();
    if (!entered) return;
    focusStep(step);
}

// Where the keyboard goes when a step is entered.
void SharePage::focusStep(Step step)
{
    switch (step) {
    case Step::Create: (m_create->isEnabled() ? m_create : m_cancelCreate)->setFocus(); break;
    case Step::Sending: m_cancelShare->setFocus(); break;
    case Step::Ready: m_copyReady->setFocus(); break;
    case Step::Idle:
        if (m_share->isEnabled()) m_share->setFocus();
        break;
    }
}

// "Share a File": the picker is a loop of its own, and the page or the model may be gone when it returns. What was picked goes to the
// flow, which outlives the page.
void SharePage::startShare()
{
    ShareModel *model = m_flow->model();
    if (!model || model->sharing() || step() == Step::Sending) return;
    const QPointer<ShareFlow> flow = m_flow;
    const QPointer<ShareModel> asked = model;
    const QPointer<SharePage> self(this);
    const QString start = m_driveFolder;
    const QString path = chooseFile ? chooseFile(start) : QFileDialog::getOpenFileName(this, pickerTitle(), start);
    if (path.isEmpty() || !flow || !asked || flow->model() != asked || asked->sharing()) return;   // (nothing chosen, or the drive changed meanwhile)
    flow->choose(path);
}

void SharePage::createLink()
{
    ShareModel *model = m_flow->model();
    const ShareFlow::State &s = m_flow->state();
    if (!model || s.step != Step::Create || s.path.isEmpty()) return;
    m_flow->setCreateProblem(QString());
    const ShareProblem p = model->share(s.path, s.lifetime);
    if (!p.ok()) {   // refused before anything was sent
        m_flow->setCreateProblem(p.sentence);
        return;
    }
    m_flow->sendingBegan();
}

void SharePage::copyToClipboard(const QString &link)
{
    if (QClipboard *c = QGuiApplication::clipboard()) c->setText(link);   // (not the clipboard guard: the link is copied to be pasted)
}

// Keyboard focus to the button of a row (found by its key), else to Share a File.
void SharePage::focusRow(const QString &key, const char *button)
{
    for (const RowWidgets &r : m_rows) {
        if (r.key != key) continue;
        QPushButton *b = r.widget->findChild<QPushButton *>(QLatin1String(button));
        if (b && !b->isHidden() && b->isEnabled()) {
            b->setFocus();
            return;
        }
    }
    if (m_share->isEnabled()) m_share->setFocus();
}

void SharePage::openQuestion()
{
    const ShareFlow::State &s = m_flow->state();
    if (m_question || s.stopKey.isEmpty() || !m_flow->model()) return;
    const QString key = s.stopKey;   // (the share's key was taken before the question: the list may change while it is open)
    auto *box = new QMessageBox(QMessageBox::Warning, say("Stop Sharing"),
                                say("Stop sharing “%1”? Its link will stop working right away. The file in your JeffDrive folder is not changed.").arg(s.stopName),
                                QMessageBox::NoButton, this);
    m_question = box;
    box->setObjectName(QStringLiteral("stopQuestion"));
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowModality(Qt::WindowModal);
    QPushButton *cancel = box->addButton(say("Cancel"), QMessageBox::ActionRole);
    QPushButton *go = box->addButton(say("Stop Sharing"), QMessageBox::ActionRole);
    cancel->setObjectName(QStringLiteral("stopCancel"));
    go->setObjectName(QStringLiteral("stopConfirm"));
    box->setDefaultButton(cancel);
    box->setEscapeButton(cancel);
    connect(go, &QPushButton::clicked, this, [this, key] {
        if (!m_flow->model()) return;
        const ShareProblem p = m_flow->model()->stop(key);
        m_flow->setListProblem(p.sentence);
        if (p.ok()) m_flow->setMessage(QString());
    });
    // (a page that is deleted takes the question with it without this: the flow keeps the question for the next page)
    connect(box, &QDialog::finished, this, [this, key] {
        m_flow->clearStop();
        focusRow(key, "stopSharing");
    });
    box->open();
}

// ---- the flow

ShareFlow::ShareFlow(QObject *parent) : QObject(parent) {}

void ShareFlow::reset() { m_s = State(); }

void ShareFlow::setModel(ShareModel *model)
{
    if (m_model) disconnect(m_model, nullptr, this, nullptr);
    m_model = model;
    reset();
    if (model) {
        connect(model, &QObject::destroyed, this, [this] {
            reset();
            Q_EMIT modelReplaced();
            Q_EMIT changed();
        });
        connect(model, &ShareModel::shareStarted, this, [this] {
            m_s.progress = ShareProgress();
            m_s.step = ShareStep::Sending;
            Q_EMIT changed();
        });
        connect(model, &ShareModel::shareProgress, this, [this](const ShareProgress &p) {
            if (p.total <= 0) return;
            m_s.progress = p;
            Q_EMIT changed();
        });
        connect(model, &ShareModel::shareFinished, this, [this](const ShareReady &made) {
            m_s.ready = made;
            m_s.copied = false;
            m_s.createProblem.clear();
            m_s.step = ShareStep::Ready;
            Q_EMIT changed();
        });
        connect(model, &ShareModel::shareFailed, this, [this](const ShareProblem &p) {
            m_s.step = ShareStep::Create;   // (the file is still chosen: it can be tried again)
            m_s.createProblem = p.sentence;
            Q_EMIT changed();
        });
        connect(model, &ShareModel::shareCancelled, this, [this] {
            m_s.path.clear();
            m_s.step = ShareStep::Idle;
            m_s.message = QCoreApplication::translate("jd::SharePage", "Canceled. No link was generated, and nothing was shared.");
            Q_EMIT changed();
        });
        connect(model, &ShareModel::listFailed, this, [this](const ShareProblem &p) { setListProblem(p.sentence); });
        connect(model, &ShareModel::linkReady, this, [this](const ShareReady &made) {
            if (QClipboard *c = QGuiApplication::clipboard()) c->setText(made.link);   // (not the clipboard guard: the link is copied to be pasted)
            m_s.listProblem.clear();
            m_s.message = QCoreApplication::translate("jd::SharePage", "Link copied to the clipboard.");
            Q_EMIT changed();
        });
        connect(model, &ShareModel::linkFailed, this, [this](const ShareProblem &p) { setListProblem(p.sentence); });
        connect(model, &ShareModel::stopFailed, this, [this](const ShareProblem &p) { setListProblem(p.sentence); });
        connect(model, &ShareModel::stopped, this, [this](const QString &name) {
            m_s.listProblem.clear();
            m_s.message = QCoreApplication::translate("jd::SharePage", "Stopped sharing “%1”. Its link no longer works.").arg(name);
            Q_EMIT changed();
        });
        if (model->sharing()) m_s.step = ShareStep::Sending;
    }
    Q_EMIT modelReplaced();
    Q_EMIT changed();
}

void ShareFlow::choose(const QString &path)
{
    m_s.createProblem.clear();
    m_s.listProblem.clear();
    m_s.message.clear();
    m_s.ready = ShareReady();
    m_s.copied = false;
    m_s.path = path;
    m_s.lifetime = ShareModel::defaultLifetime();
    m_s.step = ShareStep::Create;
    Q_EMIT changed();
}

void ShareFlow::setLifetime(ShareLifetime l)
{
    if (m_s.lifetime == l) return;
    m_s.lifetime = l;
    Q_EMIT changed();
}

void ShareFlow::sendingBegan()
{
    if (m_s.step == ShareStep::Sending) return;
    m_s.progress = ShareProgress();
    m_s.step = ShareStep::Sending;
    Q_EMIT changed();
}

void ShareFlow::cancelCreate()
{
    m_s.path.clear();
    m_s.createProblem.clear();
    m_s.step = ShareStep::Idle;
    Q_EMIT changed();
}

void ShareFlow::done()
{
    m_s.ready = ShareReady();   // (the link is forgotten)
    m_s.copied = false;
    m_s.step = ShareStep::Idle;
    Q_EMIT changed();
}

void ShareFlow::noteCopied()
{
    m_s.copied = true;
    Q_EMIT changed();
}

void ShareFlow::setCreateProblem(const QString &sentence)
{
    m_s.createProblem = sentence;
    Q_EMIT changed();
}

void ShareFlow::setListProblem(const QString &sentence)
{
    m_s.listProblem = sentence;
    Q_EMIT changed();
}

void ShareFlow::setMessage(const QString &text)
{
    m_s.message = text;
    Q_EMIT changed();
}

void ShareFlow::askToStop(const QString &key, const QString &name)
{
    m_s.stopKey = key;
    m_s.stopName = name;
}

void ShareFlow::clearStop()
{
    m_s.stopKey.clear();
    m_s.stopName.clear();
}

void SharePage::syncList()
{
    if (!m_built) return;
    ShareModel *model = m_flow ? m_flow->model() : nullptr;
    const bool on = model;
    const bool loaded = on && model->loaded();
    const bool loading = on && model->loading();
    const bool any = on && !m_rows.isEmpty();
    m_refresh->setEnabled(on && !loading);
    m_loading->setVisible(on && !any && (loading || !loaded));
    m_empty->setVisible(on && loaded && !loading && !any);
    m_rowsCard->setVisible(any);
    QStringList notes;
    if (on && (model->truncated() || model->rowCount() > kMaxRows)) notes << say("Only the first %1 links are shown.").arg(qMin(model->rowCount(), kMaxRows));
    if (on && model->skipped() > 0) notes << say("Some other files in the shared area were left alone.");
    m_note->setText(notes.join(QLatin1Char(' ')));
    m_note->setVisible(!notes.isEmpty());
}

void SharePage::syncRows()
{
    if (!m_built) return;
    QVector<ShareRow> rows;
    ShareModel *model = m_flow ? m_flow->model() : nullptr;
    if (model) rows = model->rows().mid(0, kMaxRows);
    bool same = rows.size() == m_rows.size();
    for (int i = 0; same && i < rows.size(); ++i) {
        const ShareRow &r = rows.at(i);
        same = m_rows.at(i).key == r.key && m_rows.at(i).expired == (r.state == ShareRow::State::Expired);
    }
    if (same) {   // the same rows: only their words change (the focus stays where it is)
        for (int i = 0; i < rows.size(); ++i) {
            m_rows[i].name->setFullText(rows.at(i).name);
            m_rows[i].expires->setText(rows.at(i).expiresText);
        }
    } else {
        // (a button that is deleted takes the keyboard focus with it: it goes to the same button of the same share, else to Share a File)
        QString focusKey;
        QByteArray focusButton;
        if (QWidget *fw = window()->focusWidget()) {
            for (const RowWidgets &r : m_rows)
                if (r.widget->isAncestorOf(fw)) {
                    focusKey = r.key;
                    focusButton = fw->objectName().toLatin1();
                }
        }
        for (const RowWidgets &r : m_rows) {
            r.widget->hide();
            r.widget->deleteLater();
        }
        m_rows.clear();
        for (QWidget *w : m_separators) {
            w->hide();
            w->deleteLater();
        }
        m_separators.clear();
        for (int i = 0; i < rows.size(); ++i) {
            const ShareRow &row = rows.at(i);
            if (i > 0) {
                auto *sep = new QWidget(m_rowsCard);
                sep->setFixedHeight(1);
                sep->setAutoFillBackground(true);
                m_rowsLayout->addWidget(sep);
                m_separators << sep;
            }
            RowWidgets r;
            r.key = row.key;
            r.expired = row.state == ShareRow::State::Expired;
            r.widget = new QWidget(m_rowsCard);
            r.widget->setObjectName(QStringLiteral("shareRow"));
            r.widget->setProperty("expired", row.state == ShareRow::State::Expired);
            auto *h = new QHBoxLayout(r.widget);
            h->setContentsMargins(14, 8, 14, 8);
            h->setSpacing(10);
            r.name = new ElidedLabel(r.widget);
            r.name->setObjectName(QStringLiteral("rowName"));
            r.name->setFullText(row.name);
            r.expires = plainLabel(row.expiresText, r.widget, "rowExpires");
            r.expires->setWordWrap(false);
            setColor(r.expires, jp::uiMuted());
            r.copy = makeButton(r.widget, "copyLink", say("Copy Link"), say("Copy Link, %1").arg(row.name));
            r.stop = makeButton(r.widget, "stopSharing", say("Stop Sharing"), say("Stop Sharing, %1").arg(row.name));
            r.copy->setVisible(row.state == ShareRow::State::Live);
            h->addWidget(r.name, 1);
            h->addWidget(r.expires);
            h->addWidget(r.copy);
            h->addWidget(r.stop);
            const QString key = row.key;   // (the row is found by its key, never by its place)
            const QString name = row.name;
            connect(r.copy, &QPushButton::clicked, this, [this, key] {
                if (!m_flow->model()) return;
                m_flow->setMessage(QString());
                m_flow->setListProblem(m_flow->model()->copyLink(key).sentence);
            });
            connect(r.stop, &QPushButton::clicked, this, [this, key, name] {
                if (m_question || !m_flow->model()) return;
                m_flow->askToStop(key, name);
                openQuestion();
            });
            m_rowsLayout->addWidget(r.widget);
            m_rows << r;
        }
        recolorParts();
        if (!focusKey.isEmpty()) focusRow(focusKey, focusButton.constData());
    }
    syncList();
}

} // namespace jd
