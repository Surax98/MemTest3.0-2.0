// memtest-gui: Qt6 front end for memtest. Runs the memtest binary as a child process and follows its plain
// output (plus `--progress` lines: per-thread step and per-test errors), so all test logic stays in memtest.
// Styling: resources/theme.qss, colours from Theme::tokens below. memtest needs `cmake --build build --target cap` once to lock memory.
// usage: memtest-gui        self-check: memtest-gui --selftest <dir>  (real 64 MB run, saves idle/running/done screenshots)
#include <QtWidgets>
#include <QSvgRenderer>
#include <csignal>
#include <unistd.h>

namespace Theme {
// The one place colours live: theme.qss uses them as @TOKENS, icons and log lines via c().
const QMap<QString, QString> tokens = {
    { "BG", "#0A0C10" }, { "PANEL", "#11141A" }, { "BORDER", "#1E232B" }, { "INNER", "#0D1015" },
    { "INNER_BORDER", "#262C37" }, { "BUTTON", "#161A21" }, { "TEXT", "#E8EBF0" }, { "SECONDARY", "#9AA3B2" },
    { "MUTED", "#8A93A3" }, { "TIMESTAMP", "#6B7484" }, { "ACCENT", "#5B8CFF" }, { "ACCENT_LIGHT", "#C3D4FF" },
    { "SUCCESS", "#3DD68C" }, { "ERR_TEXT", "#FF8A7C" }, { "ERR_BG", "#2A1517" }, { "ERR_BORDER", "#5A2A2A" },
    { "OK_BG", "#0F1A15" }, { "OK_BORDER", "#1D3B2C" }, { "OK_LABEL", "#7FC9A2" }, { "OK_NOTE", "#A9D9BF" },
    { "TRACK", "#1A1F28" }, { "QUEUED", "#3A4150" }, { "RUN_BG", "#131A2A" }, { "INFO", "#8FB0FF" }, { "WARN", "#F5A524" },
};
QString c(const char *k) { return tokens.value(k); }

QString styleSheet()
{
    QFile f(":/theme.qss");
    if (!f.open(QIODevice::ReadOnly)) qWarning("theme.qss missing from resources");
    QString qss = QString::fromUtf8(f.readAll());
    QStringList keys = tokens.keys();
    std::sort(keys.begin(), keys.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });   // @INNER_BORDER before @INNER
    for (const QString &k : keys) qss.replace("@" + k, tokens[k]);
    return qss;
}

QIcon icon(const QString &name, const char *colour)
{
    QFile f(":/icons/" + name + ".svg");
    if (!f.open(QIODevice::ReadOnly)) qWarning("icon %s missing", qPrintable(name));
    QSvgRenderer r(f.readAll().replace("currentColor", c(colour).toUtf8()));
    QPixmap pm(64, 64);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    r.render(&p);
    return QIcon(pm);
}
}

static QLabel *label(const QString &text, const char *name, bool mono = false)
{
    auto l = new QLabel(text);
    l->setObjectName(name);
    if (mono) l->setProperty("mono", true);
    return l;
}

// Small uppercase label; QSS has no letter-spacing, so it is set on the font.
static QLabel *caps(const QString &text, const char *name)
{
    auto l = label(text.toUpper(), name);
    QFont f = l->font();
    f.setLetterSpacing(QFont::PercentageSpacing, 108);
    l->setFont(f);
    return l;
}

static void setState(QWidget *w, const char *prop, const QVariant &v)
{
    if (w->property(prop) == v) return;
    w->setProperty(prop, v);
    // children too: QSS like `#errCard[bad="true"] QLabel#errCount` is only re-applied on polish
    QList<QWidget *> all = w->findChildren<QWidget *>();
    for (QWidget *x : all << w) {
        x->style()->unpolish(x);
        x->style()->polish(x);
    }
}

static QString hms(qint64 ms)
{
    qint64 s = qMax<qint64>(ms, 0) / 1000;
    return QString("%1:%2:%3").arg(s / 3600, 2, 10, QChar('0')).arg(s / 60 % 60, 2, 10, QChar('0')).arg(s % 60, 2, 10, QChar('0'));
}

static QString mss(double sec)
{
    int s = int(sec + 0.5);
    return s >= 3600 ? hms(s * 1000LL) : QString("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
}

// One test from the config. state: queued | running | passed | partial | failed | off
class TestTile : public QFrame {
public:
    QLabel *num, *status = label("Queued", "tileStatus"), *time = label("—", "tileTime", true), *err = label("", "tileErr", true);
    QProgressBar *bar = new QProgressBar;

    explicit TestTile(int n)
    {
        setObjectName("tile");
        num = label(QString("%1").arg(n, 2, 10, QChar('0')), "tileNum", true);
        bar->setObjectName("tileBar");
        bar->setTextVisible(false);
        bar->setRange(0, 1000);
        auto g = new QGridLayout(this);
        g->setContentsMargins(12, 12, 12, 12);
        g->setVerticalSpacing(10);
        g->addWidget(num, 0, 0);
        g->addWidget(status, 0, 1, Qt::AlignRight | Qt::AlignVCenter);
        g->addWidget(bar, 1, 0, 1, 2);
        g->addWidget(time, 2, 0);
        g->addWidget(err, 2, 1, Qt::AlignRight);
        setAccessibleName(QString("Test %1").arg(n));
    }

    void set(const char *state, const QString &st, double frac, const QString &t, long errors, bool showErr, const QString &tip)
    {
        for (QWidget *w : std::initializer_list<QWidget *>{ this, num, status, bar }) setState(w, "state", state);
        status->setText(st);
        bar->setValue(int(frac * 1000));
        time->setText(t);
        err->setText(showErr ? QString("%1 err").arg(errors) : "");
        setState(err, "bad", errors > 0);
        setToolTip(tip);
        setAccessibleDescription(st);
    }
};

// One thin segment per cycle: done = success, current = accent, pending = track.
class Segments : public QWidget {
public:
    int total = 1, done = 0, current = -1;
    Segments() { setFixedHeight(4); }
    void set(int t, int d, int cur)
    {
        total = qMax(1, t), done = d, current = cur;
        update();
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        const qreal gap = 4, w = (width() - gap * (total - 1)) / total;
        for (int i = 0; i < total; i++) {
            p.setBrush(QColor(Theme::c(i < done ? "SUCCESS" : i == current ? "ACCENT" : "TRACK")));
            p.drawRoundedRect(QRectF(i * (w + gap), 0, w, height()), 2, 2);
        }
    }
};

class Stepper : public QFrame {
public:
    int lo, hi, v = 0;
    QToolButton *minus = new QToolButton, *plus = new QToolButton;
    QLabel *val = label("", "stepValue", true);

    Stepper(int lo_, int hi_, int start) : lo(lo_), hi(hi_)
    {
        setObjectName("stepper");
        minus->setText("−");
        plus->setText("+");
        minus->setAccessibleName("Fewer cycles");
        plus->setAccessibleName("More cycles");
        minus->setToolTip("Fewer cycles");
        plus->setToolTip("More cycles (0 = endless)");
        val->setAlignment(Qt::AlignCenter);
        val->setAccessibleName("Cycles");
        setToolTip("Test cycles, ∞ = endless");
        for (auto *b : { minus, plus }) { b->setAutoRepeat(true); b->setFocusPolicy(Qt::StrongFocus); }
        auto h = new QHBoxLayout(this);
        h->setContentsMargins(0, 0, 0, 0);
        h->setSpacing(0);
        h->addWidget(minus);
        h->addWidget(val, 1);
        h->addWidget(plus);
        connect(minus, &QToolButton::clicked, this, [this] { setValue(v - 1); });
        connect(plus, &QToolButton::clicked, this, [this] { setValue(v + 1); });
        setValue(start);
    }
    void setValue(int x)
    {
        v = qBound(lo, x, hi);
        val->setText(v ? QString::number(v) : "∞");
        minus->setEnabled(isEnabled() && v > lo);
        plus->setEnabled(isEnabled() && v < hi);
    }
    void changeEvent(QEvent *e) override
    {
        QFrame::changeEvent(e);
        if (e->type() == QEvent::EnabledChange) setValue(v);
    }
};

// Read-only console: time · level · message, filterable, auto-scrolls unless the user scrolled up
// (QPlainTextEdit::appendHtml only follows the end when the view is already at the bottom).
class LogView : public QPlainTextEdit {
public:
    struct Entry { QString time, level, msg; };
    QVector<Entry> entries;
    bool errorsOnly = false;

    LogView()
    {
        setObjectName("console");
        setReadOnly(true);
        setMinimumHeight(180);
        setPlaceholderText("Log messages appear here.");
        setLineWrapMode(QPlainTextEdit::NoWrap);
    }
    bool shown(const Entry &e) const { return !errorsOnly || e.level == "ERROR"; }
    static QString html(const Entry &e)
    {
        const char *col = e.level == "PASS" ? "SUCCESS" : e.level == "ERROR" ? "ERR_TEXT" : e.level == "WARN" ? "WARN" : "INFO";
        return QString("<span style='color:%1'>%2</span>&nbsp;&nbsp;&nbsp;<span style='color:%3'>%4</span>%5"
                       "<span style='color:%6'>%7</span>")
            .arg(Theme::c("TIMESTAMP"), e.time, Theme::c(col), e.level, QString("&nbsp;").repeated(8 - e.level.size()),
                 Theme::c("TEXT"), e.msg.toHtmlEscaped());
    }
    void add(const QString &level, const QString &msg)
    {
        entries.push_back({ QTime::currentTime().toString("hh:mm:ss"), level, msg });
        if (shown(entries.back())) appendHtml(html(entries.back()));
    }
    void setErrorsOnly(bool on)
    {
        errorsOnly = on;
        clear();
        for (const Entry &e : entries) if (shown(e)) appendHtml(html(e));
    }
    QString text() const
    {
        QStringList out;
        for (const Entry &e : entries) if (shown(e)) out << QString("%1  %2  %3").arg(e.time, e.level.leftJustified(5), e.msg);
        return out.join('\n');
    }
    void reset() { entries.clear(); clear(); }
};

static QFrame *panel(QLayout *l, const char *name = "panel")
{
    auto f = new QFrame;
    f->setObjectName(name);
    f->setLayout(l);
    l->setContentsMargins(20, 18, 20, 20);
    return f;
}

static QWidget *field(const char *title, QWidget *control)
{
    auto w = new QWidget;
    auto v = new QVBoxLayout(w);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(6);
    v->addWidget(caps(title, "fieldLabel"));
    v->addWidget(control);
    return w;
}

static QWidget *legendItem(const char *state, const char *text)
{
    auto w = new QWidget;
    auto h = new QHBoxLayout(w);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(6);
    auto d = label("", "dot");
    d->setProperty("state", state);
    h->addWidget(d);
    h->addWidget(label(text, "legend"));
    return w;
}

// Root marker used in the Pages field: green dot = works without root, amber lock = needs root.
static QIcon rootIcon(bool rootless)
{
    QIcon i = Theme::icon(rootless ? "dot" : "lock", rootless ? "SUCCESS" : "WARN");
    i.addPixmap(i.pixmap(64, 64), QIcon::Disabled);   // keep the marker's colour on greyed-out entries
    return i;
}

static QWidget *marker(bool rootless, const char *text, QLabel **textOut = nullptr)
{
    auto w = new QWidget;
    auto h = new QHBoxLayout(w);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(6);
    auto i = new QLabel;
    i->setPixmap(rootIcon(rootless).pixmap(12, 12));
    h->addWidget(i);
    QLabel *t = label(text, "legend");
    h->addWidget(t);
    if (textOut) *textOut = t;
    return w;
}

class Window : public QWidget {
public:
    QString memtest, result;
    QStringList extraArgs;
    QProcess proc;

    // setup
    QComboBox *cfg = new QComboBox, *mode = new QComboBox;
    QPushButton *open = new QPushButton("Open…"), *start = new QPushButton;
    Stepper *cycles = new Stepper(0, 250, 3);
    QWidget *cfgField, *modeField, *cycField;
    QGridLayout *setupGrid = new QGridLayout;
    // header
    QLabel *pillDot = label("", "pillDot"), *pillText = label("Idle", "pillText"), *testCount = label("", "testCount", true);
    // status
    QLabel *overline = caps("Not started", "overline"), *title = label("Ready", "bigTitle"), *subtitle = label("", "subtitle"),
           *pct = label("0%", "bigPct", true), *elapsed = label("—", "statValue", true),
           *remaining = label("—", "statValue", true), *memory = label("—", "statValue", true);
    QProgressBar *bar = new QProgressBar;
    Segments *segments = new Segments;
    QFrame *errCard;
    QLabel *errCount = label("0", "errCount", true), *errNote = label("", "errNote"), *shield = label("", "errIcon");
    QBoxLayout *statusRow = new QBoxLayout(QBoxLayout::LeftToRight);
    // tests + log
    QLabel *testsFrom = label("", "note"), *testsNote = label("", "counter", true);
    QGridLayout *tileGrid = new QGridLayout;
    QVector<TestTile *> tiles;
    int tileCols = 0;
    // page sizes, from `memtest --list`: one size from the dropdown, or a rotation of the checked sizes
    struct PageSize { int kb; bool rootless, current; QString name; };
    QVector<PageSize> pageSizes;
    QComboBox *pageCombo = new QComboBox;
    QCheckBox *rotate = new QCheckBox("Rotate page sizes");
    QVector<QCheckBox *> pageChecks;
    QWidget *pagesBox = new QWidget, *pageChecksBox = new QWidget;
    QGridLayout *pageGrid = new QGridLayout;
    int pageCols = 0, lastPageIndex = 0;
    const bool isRoot = geteuid() == 0;
    // Root without starting the GUI as root: `pkexec memtest --serve` is started once (one password
    // prompt) and runs every later test as root; MEMTEST_ELEVATE replaces pkexec (e.g. "sudo -n").
    QProcess helper;
    bool helperReady = false, helperRun = false, elevating = false;
    QVector<std::function<void()>> pendingReverts;   // undo root-only picks if access is refused
    QLabel *legendOkText = nullptr;
    QWidget *legendRoot = nullptr;
    std::function<void()> onFinished;   // selftest hook
    bool busy() const { return proc.state() != QProcess::NotRunning || helperRun; }
    bool elevated() const { return isRoot || helperReady; }
    QString lockState;   // "ok" / "missing": can memtest pin its memory (from `memtest --list`)
    static QStringList elevateCmd() { return QProcess::splitCommand(qEnvironmentVariable("MEMTEST_ELEVATE", "pkexec")); }
    QPushButton *allBtn = new QPushButton("All"), *errBtn = new QPushButton("Errors only");
    QToolButton *copyBtn = new QToolButton;
    LogView *log = new LogView;

    // config (from `memtest --list` or the run's own header) and run state, all from memtest output
    QVector<int> seq, thrStep;
    QVector<double> thrDone, weights;   // share of its current step each thread has done; relative cost per step
    QVector<bool> enabled;
    QString funcs[16];
    long errNow[16] = {}, errAtCycle[16] = {};
    QHash<int, double> stepEnd;   // step (-1 fill .. nseq verify) -> seconds into the cycle when all threads finished it
    int cycle = 0, lastDone = -2, steps = 0, nthr = 0, runCycles = 0;
    long totalErrors = 0, errorsAtCycle = 0, memMB = 0;
    QString pages;   // this cycle's page size, e.g. "2 MB"
    QElapsedTimer runClock, stepClock;
    QTimer tick;

    Window()
    {
        setWindowTitle("MemTest: 4.0+1.0 for Linux");
        resize(1280, 1000);
        setMinimumWidth(420);

        // ---- header
        auto logo = label("", "logo");
        logo->setFixedSize(38, 38);
        logo->setAlignment(Qt::AlignCenter);
        logo->setPixmap(Theme::icon("chip", "ACCENT").pixmap(20, 20));
        auto pill = new QFrame;
        pill->setObjectName("pill");
        auto ph = new QHBoxLayout(pill);
        ph->setContentsMargins(12, 6, 14, 6);
        ph->setSpacing(8);
        ph->addWidget(pillDot);
        ph->addWidget(pillText);
        auto header = new QHBoxLayout;
        header->setSpacing(12);
        header->addWidget(logo);
        header->addWidget(label("MemTest: 4.0+1.0", "appTitle"));
        header->addWidget(caps("for Linux", "badge"));
        header->addStretch();
        header->addWidget(pill);
        header->addSpacing(2);
        header->addWidget(testCount);

        // ---- setup
        mode->addItems({ "Linux optimized", "Classic" });
        mode->setToolTip("Linux optimized: one thread per CPU, all free memory, page size rotating per cycle\n"
                         "(2 MB and 4 KB; every mTHP size when memtest runs as root).\n"
                         "Classic: thread count and memory sizing of 32-bit worker processes, 4 KB pages.");
        cfg->setToolTip("Test configuration");
        cfg->setAccessibleName("Config");
        mode->setAccessibleName("Mode");
        open->setIcon(Theme::icon("folder", "SECONDARY"));
        open->setToolTip("Open a .cfg file");
        start->setObjectName("primary");
        for (QWidget *w : std::initializer_list<QWidget *>{ cfg, mode, open, start }) w->setMinimumHeight(44);
        cfg->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        auto cfgRow = new QWidget;
        auto ch = new QHBoxLayout(cfgRow);
        ch->setContentsMargins(0, 0, 0, 0);
        ch->setSpacing(8);
        ch->addWidget(cfg, 1);
        ch->addWidget(open);
        cfgField = field("Config", cfgRow);
        modeField = field("Mode", mode);
        cycField = field("Cycles", cycles);

        // ---- pages: dropdown (preset to the current size) + optional rotation checkboxes
        pageCombo->setAccessibleName("Page size");
        pageCombo->setToolTip("Page size of the test memory");
        pageCombo->setMinimumSize(200, 44);
        pageCombo->setIconSize(QSize(12, 12));
        rotate->setToolTip("Use the checked sizes in turn, one per cycle, in the order shown");
        auto pr = new QWidget;
        auto ph2 = new QHBoxLayout(pr);
        ph2->setContentsMargins(0, 0, 0, 0);
        ph2->setSpacing(16);
        ph2->addWidget(pageCombo);
        ph2->addWidget(rotate);
        ph2->addStretch();
        ph2->addWidget(marker(true, "no root", &legendOkText));
        ph2->addWidget(legendRoot = marker(false, "needs root"));
        pageGrid->setContentsMargins(0, 2, 0, 0);
        pageGrid->setHorizontalSpacing(20);
        pageGrid->setVerticalSpacing(10);
        pageChecksBox->setLayout(pageGrid);
        pageChecksBox->hide();
        auto pv = new QVBoxLayout(pagesBox);
        pv->setContentsMargins(0, 0, 0, 0);
        pv->setSpacing(12);
        pv->addWidget(field("Pages", pr));
        pv->addWidget(pageChecksBox);
        connect(rotate, &QCheckBox::toggled, this, [this](bool on) {
            pageChecksBox->setVisible(on);
            pageCombo->setEnabled(!on);
            updateStart();
        });
        cycles->setMinimumWidth(132);
        setupGrid->setHorizontalSpacing(12);
        setupGrid->setVerticalSpacing(12);

        // ---- status: progress card + errors card
        bar->setTextVisible(false);
        bar->setRange(0, 1000);
        auto titles = new QVBoxLayout;
        titles->setSpacing(6);
        titles->addWidget(overline);
        titles->addWidget(title);
        titles->addWidget(subtitle);
        subtitle->setWordWrap(true);
        auto head = new QHBoxLayout;
        head->addLayout(titles, 1);
        head->addWidget(pct, 0, Qt::AlignRight | Qt::AlignBottom);
        auto stats = new QGridLayout;
        stats->setVerticalSpacing(4);
        const char *names[] = { "Elapsed", "Remaining", "Memory under test" };
        QLabel *vals[] = { elapsed, remaining, memory };
        for (int i = 0; i < 3; i++) {
            stats->addWidget(label(names[i], "statLabel"), 0, i);
            stats->addWidget(vals[i], 1, i);
            stats->setColumnStretch(i, 1);
        }
        auto sv = new QVBoxLayout;
        sv->setSpacing(0);
        sv->addLayout(head);
        sv->addSpacing(18);
        sv->addWidget(bar);
        sv->addSpacing(8);
        sv->addWidget(segments);
        sv->addSpacing(18);
        sv->addLayout(stats);
        auto mainCard = panel(sv);
        mainCard->layout()->setContentsMargins(24, 22, 24, 22);

        auto eh = new QHBoxLayout;
        eh->addWidget(caps("Errors", "errLabel"));
        eh->addStretch();
        eh->addWidget(shield);
        auto ev = new QVBoxLayout;
        ev->setSpacing(16);
        ev->addLayout(eh);
        ev->addStretch();
        ev->addWidget(errCount);
        ev->addStretch();
        ev->addWidget(errNote);
        errNote->setWordWrap(true);
        errCard = panel(ev, "errCard");
        errCard->layout()->setContentsMargins(24, 22, 24, 22);
        errCard->setMinimumWidth(260);
        statusRow->setSpacing(16);
        statusRow->addWidget(mainCard, 2);
        statusRow->addWidget(errCard, 1);

        // ---- tests
        auto th = new QHBoxLayout;
        th->setSpacing(10);
        th->addWidget(label("Tests", "panelTitle"));
        th->addWidget(testsFrom, 0, Qt::AlignBaseline);
        th->addStretch();
        th->setSpacing(14);
        th->addWidget(legendItem("passed", "Passed"));
        th->addWidget(legendItem("running", "Running"));
        th->addWidget(legendItem("queued", "Queued"));
        th->addWidget(testsNote);
        tileGrid->setSpacing(10);
        auto tv = new QVBoxLayout;
        tv->setSpacing(14);
        tv->addLayout(th);
        tv->addLayout(tileGrid);

        // ---- log
        for (auto *b : { allBtn, errBtn }) { b->setObjectName("seg"); b->setCheckable(true); b->setAutoExclusive(true); }
        allBtn->setChecked(true);
        allBtn->setToolTip("Show all log lines");
        errBtn->setToolTip("Show only errors");
        copyBtn->setObjectName("iconBtn");
        copyBtn->setIcon(Theme::icon("copy", "SECONDARY"));
        copyBtn->setIconSize(QSize(14, 14));
        copyBtn->setToolTip("Copy log to clipboard");
        copyBtn->setAccessibleName("Copy log to clipboard");
        auto lh = new QHBoxLayout;
        lh->setSpacing(6);
        lh->addWidget(label("Log", "panelTitle"));
        lh->addStretch();
        lh->addWidget(allBtn);
        lh->addWidget(errBtn);
        lh->addWidget(copyBtn);
        auto lv = new QVBoxLayout;
        lv->setSpacing(12);
        lv->addLayout(lh);
        lv->addWidget(log, 1);

        // ---- page: centred column, max 1230 px, scrolls when the window is short
        auto content = new QWidget;
        content->setMaximumWidth(1230);
        auto cv = new QVBoxLayout(content);
        cv->setContentsMargins(0, 0, 0, 0);
        cv->setSpacing(16);
        cv->addLayout(header);
        auto setup = panel(setupGrid);
        setup->layout()->setContentsMargins(14, 14, 14, 14);
        cv->addWidget(setup);
        cv->addLayout(statusRow);
        cv->addWidget(panel(tv));
        cv->addWidget(panel(lv), 1);
        auto page = new QWidget;
        page->setObjectName("page");
        auto pageRow = new QHBoxLayout(page);
        pageRow->setContentsMargins(24, 20, 24, 24);
        pageRow->addWidget(content);
        auto scroll = new QScrollArea;
        scroll->setWidget(page);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto root = new QVBoxLayout(this);
        root->setContentsMargins(0, 0, 0, 0);
        root->addWidget(scroll);

        // ---- memtest next to this binary (same build dir) or on PATH; configs from the repo's configs/ (MEMTEST_CONFIG_DIR)
        QString here = QDir(QCoreApplication::applicationDirPath()).filePath("memtest");
        memtest = QFileInfo(here).isExecutable() ? here : QStandardPaths::findExecutable("memtest");
        if (!memtest.isEmpty()) {
            QDir cd(QDir(QCoreApplication::applicationDirPath()).filePath(qEnvironmentVariable("MEMTEST_CONFIG_DIR", MEMTEST_CONFIG_DIR)));   // relative = next to the binary; env overrides (tests)
            for (const QFileInfo &f : cd.entryInfoList({ "*.cfg" }, QDir::Files, QDir::Name))
                cfg->addItem(f.completeBaseName(), f.absoluteFilePath());
            int a = cfg->findText("Absolut", Qt::MatchStartsWith);
            if (a >= 0) cfg->setCurrentIndex(a);
        } else
            log->add("ERROR", "memtest binary not found: build it with `cmake --build build`.");

        connect(open, &QPushButton::clicked, this, [this] {
            QString f = QFileDialog::getOpenFileName(this, "Test configuration", {}, "Config (*.cfg)");
            if (f.isEmpty()) return;
            cfg->addItem(QFileInfo(f).completeBaseName(), f);
            cfg->setCurrentIndex(cfg->count() - 1);
        });
        connect(cfg, &QComboBox::currentIndexChanged, this, [this] { loadTests(); });
        connect(start, &QPushButton::clicked, this, [this] { busy() ? stop() : run(); });
        connect(pageCombo, &QComboBox::currentIndexChanged, this, [this](int i) {
            if (i < 0 || i >= pageSizes.size()) return;
            const int prev = lastPageIndex;
            lastPageIndex = i;
            if (!pageSizes[i].rootless && !elevated())
                requestRoot([this, prev] {
                    QSignalBlocker b(pageCombo);
                    pageCombo->setCurrentIndex(prev);
                    lastPageIndex = prev;
                });
        });
        helper.setProcessChannelMode(QProcess::MergedChannels);
        connect(&helper, &QProcess::readyReadStandardOutput, this, [this] {
            while (helper.canReadLine()) {
                const QString l = QString::fromLocal8Bit(helper.readLine()).trimmed();
                if (l == "serve ready") {
                    helperReady = true;
                    elevating = false;
                    pendingReverts.clear();
                    log->add("INFO", "Root access granted · every page size is available");
                    updateMarkers();
                    updateStart();
                } else if (l.startsWith("run exited ")) {
                    helperRun = false;
                    finished(l.mid(11).toInt(), QProcess::NormalExit);
                } else if (helperRun)
                    line(l);
            }
            refresh();
        });
        connect(&helper, &QProcess::finished, this, [this](int code, QProcess::ExitStatus) { helperGone(code); });
        connect(&helper, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) helperGone(-1);
        });
        connect(mode, &QComboBox::currentIndexChanged, this, [this] { refresh(); });
        connect(allBtn, &QPushButton::toggled, this, [this](bool on) { log->setErrorsOnly(!on); });
        connect(copyBtn, &QToolButton::clicked, this, [this] { QGuiApplication::clipboard()->setText(log->text()); });
        proc.setProcessChannelMode(QProcess::MergedChannels);
        connect(&proc, &QProcess::readyReadStandardOutput, this, [this] {
            while (proc.canReadLine()) line(QString::fromLocal8Bit(proc.readLine()).trimmed());
            refresh();
        });
        connect(&proc, &QProcess::finished, this, [this](int code, QProcess::ExitStatus st) { finished(code, st); });
        connect(&proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) log->add("ERROR", "Could not start memtest: " + proc.errorString());
        });
        connect(&tick, &QTimer::timeout, this, [this] { refresh(); });
        loadTests();
        relayout();
    }

    // ---------------------------------------------------------------- config
    void clearConfig()
    {
        for (QString &f : funcs) f.clear();
        seq.clear();
        enabled.clear();
        steps = 0;
    }

    // Test list of the selected config, from `memtest <cfg> --list` (memtest's own parser), so tiles match before a run.
    void loadTests()
    {
        clearConfig();
        result.clear();
        cycle = 0;
        if (!memtest.isEmpty() && cfg->count()) {
            QProcess p;
            p.start(memtest, { cfg->currentData().toString(), "--list" });
            if (p.waitForFinished(5000) && p.exitCode() == 0)
                for (const QByteArray &l : p.readAllStandardOutput().split('\n')) line(QString::fromLocal8Bit(l).trimmed());
            else log->add("ERROR", "Could not read config " + cfg->currentText() + ": " + p.readAllStandardError().trimmed());
        }
        setTiles(enabled.size());
        updateStart();
        refresh();
    }

    int testOf(int s) const { return s >= 0 && s < seq.size() ? seq[s] : 0; }   // fill and final verify are Test 0's RefreshStable

    // ---------------------------------------------------------------- run control
    void run()
    {
        QStringList args{ cfg->currentData().toString(), "--cycles", QString::number(cycles->v), "--progress" };
        if (mode->currentIndex() == 0) args << "--linux";
        if (QString pg = pagesArg(); !pg.isEmpty() && mode->currentIndex() == 0) args << "--pages" << pg;   // classic: always 4 KB
        args << extraArgs;
        clearConfig();   // the run prints the config again
        thrStep.clear();
        thrDone.clear();
        weights.clear();
        stepEnd.clear();
        log->reset();
        result.clear();
        cycle = nthr = 0;
        lastDone = -2;
        totalErrors = errorsAtCycle = memMB = 0;
        pages.clear();
        std::fill(std::begin(errNow), std::end(errNow), 0);
        std::fill(std::begin(errAtCycle), std::end(errAtCycle), 0);
        runCycles = cycles->v;
        log->add("INFO", QString("Loaded config %1 · %2").arg(cfg->currentText(), mode->currentText()));
        log->add("INFO", QString("Loaded %1 tests · %2").arg(tiles.size()).arg(runCycles ? QString("%1 cycles").arg(runCycles) : "endless cycles"));
        if (helperReady && !isRoot) {   // run as root through the helper
            helper.write(("run\t" + args.join('\t') + "\n").toLocal8Bit());
            helperRun = true;
        } else
            proc.start(memtest, args);
        runClock.start();
        stepClock.start();
        tick.start(1000);
        for (QWidget *w : std::initializer_list<QWidget *>{ cfg, open, mode, cycles, pagesBox }) w->setEnabled(false);
        refresh();
    }

    void stop()
    {
        if (helperRun) helper.write("stop\n");
        else ::kill((pid_t)proc.processId(), SIGINT);   // memtest finishes the current block, then prints its summary
        start->setEnabled(false);
        start->setText("Stopping…");
        log->add("INFO", "Stopping after the current block…");
    }

    void finished(int code, QProcess::ExitStatus st)
    {
        tick.stop();
        if (st == QProcess::CrashExit) result = "CRASHED";
        else if (result.isEmpty()) result = code == 0 ? "PASSED" : code == 1 ? "FAILED" : "ABORTED";   // 2 usage, 3 no memory
        QString tail = QString("%1 error(s) · %2").arg(totalErrors).arg(hms(runClock.elapsed()));
        if (result == "PASSED") {
            log->add("PASS", QString("Cycle %1 completed with %2 errors").arg(cycle).arg(totalErrors - errorsAtCycle));
            log->add("PASS", QString("Test passed · %1 cycle(s) · %2").arg(cycle).arg(tail));
        } else if (result == "STOPPED") log->add("INFO", "Stopped by user · " + tail);
        else if (result == "CRASHED") log->add("ERROR", "memtest exited unexpectedly · " + tail);
        else if (result == "ABORTED") log->add("ERROR", QString("Test aborted · memtest exited with code %1 · %2").arg(code).arg(tail));
        else log->add("ERROR", "Test failed · " + tail);
        for (QWidget *w : std::initializer_list<QWidget *>{ cfg, open, mode, cycles, pagesBox }) w->setEnabled(true);
        updateStart();
        if (onFinished) onFinished();
        refresh();
    }

    // One line of memtest's plain output (see memtest.c: plain mode, --progress and --list).
    void line(const QString &l)
    {
        QRegularExpressionMatch m;
        auto is = [&](const char *re) { return (m = QRegularExpression(re).match(l)).hasMatch(); };
        if (is(R"(^threads((?: -?\d+)*)$)")) {
            thrStep.clear();
            for (const QString &x : m.captured(1).split(' ', Qt::SkipEmptyParts)) thrStep << x.toInt();
        } else if (is(R"(^stepdone((?: \d+)*)$)")) {
            thrDone.clear();
            for (const QString &x : m.captured(1).split(' ', Qt::SkipEmptyParts)) thrDone << x.toInt() / 1000.0;
        } else if (is(R"(^weights (?:model|measured)((?: [\d.]+)*)$)")) {   // model at start, then each cycle's real durations
            weights.clear();
            for (const QString &x : m.captured(1).split(' ', Qt::SkipEmptyParts)) weights << x.toDouble();
        } else if (is(R"(^errors((?: \d+)*)$)")) {
            const QStringList v = m.captured(1).split(' ', Qt::SkipEmptyParts);
            for (int t = 0; t < v.size() && t < 16; t++) errNow[t] = qMax(errNow[t], v[t].toLong());
        } else if (is(R"(, (\d+) steps per cycle)")) {
            steps = m.captured(1).toInt();
        } else if (is(R"(^memory lock: (\w+)$)")) {
            lockState = m.captured(1);
        } else if (is(R"(^page sizes: (.*)$)")) {
            if (pageSizes.isEmpty()) {
                auto it = QRegularExpression(R"((\d+) ([KM]B) \((no root|root)(, current)?\))").globalMatch(m.captured(1));
                while (it.hasNext()) {
                    auto x = it.next();
                    int kb = x.captured(1).toInt() * (x.captured(2) == "MB" ? 1024 : 1);
                    pageSizes << PageSize{ kb, x.captured(3) == "no root", !x.captured(4).isEmpty(), x.captured(1) + " " + x.captured(2) };
                }
                buildPages();
            }
        } else if (is(R"(^sequence:(.*)$)")) {
            for (const QString &x : m.captured(1).split(' ', Qt::SkipEmptyParts)) seq << x.toInt();
        } else if (is(R"(^test +(\d+): (\w+), block (-?\d+), (\w+)$)")) {
            int t = m.captured(1).toInt() & 15;
            funcs[t] = m.captured(2);
            if (enabled.size() <= t) enabled.resize(t + 1);
            enabled[t] = m.captured(4) == "enabled";
        } else if (is(R"(^cycle (\d+): (\d+) threads x .* = (\d+) MB \((.*)\)$)")) {
            int c = m.captured(1).toInt();
            nthr = m.captured(2).toInt();
            memMB = m.captured(3).toLong();
            if (c == 1)
                log->add("INFO", QString("Started %1 threads · %2 MB under test (%3)").arg(nthr).arg(memMB).arg(m.captured(4)));
            else {
                long e = totalErrors - errorsAtCycle;
                log->add(e ? "ERROR" : "PASS", QString("Cycle %1 completed with %2 errors").arg(c - 1).arg(e));
                log->add("INFO", QString("Cycle %1 started").arg(c));
            }
            errorsAtCycle = totalErrors;
            std::copy(std::begin(errNow), std::end(errNow), std::begin(errAtCycle));
            cycle = c;
            lastDone = -2;
            stepEnd.clear();
            thrStep.fill(-2);
            thrDone.fill(0);
            stepClock.start();
        } else if (is(R"(^cycle \d+  step +(\d+)/(\d+) .*\s([\d.]+) s .*errors (\d+)$)")) {
            lastDone = m.captured(1).toInt() - 2;
            steps = m.captured(2).toInt();
            stepEnd[lastDone] = m.captured(3).toDouble();
            totalErrors = qMax(totalErrors, m.captured(4).toLong());
            stepClock.start();
        } else if (is(R"(^warning: (.*)$)")) {
            QString w = m.captured(1);
            if (w.contains("mlock")) w += " · fix once: sudo setcap cap_ipc_lock+ep " + memtest;
            log->add("WARN", w);
        } else if (is(R"(^pages: (\d+ [KM]B)(.*)$)")) {
            pages = m.captured(1);
            log->add("INFO", QString("Cycle %1 · %2 pages%3").arg(cycle).arg(pages, m.captured(2)));
        } else if (is(R"(^\*\*\* ERROR [\d:]+\s+(test (\d+), cycle \d+, thread (\d+),.*)$)")) {
            log->add("ERROR", m.captured(1));
            totalErrors++;
        } else if (is(R"(^test +(\d+): (\d+) error)")) {   // final per-test totals
            errNow[m.captured(1).toInt() & 15] = m.captured(2).toLong();
        } else if (is(R"(^(PASSED|FAILED|ABORTED|STOPPED by user) after .*: (\d+) error)")) {
            result = m.captured(1).startsWith("STOPPED") ? "STOPPED" : m.captured(1);
            totalErrors = m.captured(2).toLong();   // final, authoritative count
        } else if (!l.isEmpty() && !l.startsWith("memtest (")) {
            log->add("INFO", l);   // config warnings and anything unexpected
        }
    }

    // ---------------------------------------------------------------- page sizes
    void buildPages()
    {
        {
            QSignalBlocker b(pageCombo);
            for (const PageSize &p : pageSizes) {
                pageCombo->addItem(p.name + (p.current ? "  (current)" : ""), p.kb);
                if (p.current) pageCombo->setCurrentIndex(lastPageIndex = pageCombo->count() - 1);
                auto c = new QCheckBox(p.name);
                c->setIconSize(QSize(12, 12));
                c->setChecked(p.rootless);
                c->setProperty("kb", p.kb);
                connect(c, &QCheckBox::toggled, this, [this, c, rootless = p.rootless](bool on) {
                    if (on && !rootless && !elevated())
                        requestRoot([c] {
                            QSignalBlocker b(c);
                            c->setChecked(false);
                        });
                    updateStart();
                });
                pageChecks << c;
            }
        }
        updateMarkers();
        pageCols = 0;
        relayout();
    }

    // Green dot = usable now; amber lock = needs root (asked for when picked). All green once root.
    void updateMarkers()
    {
        for (int i = 0; i < pageSizes.size() && i < pageChecks.size(); i++) {
            const bool ok = pageSizes[i].rootless || elevated();
            const QString tip = pageSizes[i].rootless ? "Works without root"
                              : ok ? "Runs as root: memtest switches the system THP setting for this size during its cycles, restored at exit"
                                   : "Needs root: you will be asked for your password";
            pageCombo->setItemIcon(i, rootIcon(ok));
            pageCombo->setItemData(i, tip, Qt::ToolTipRole);
            pageChecks[i]->setIcon(rootIcon(ok));
            pageChecks[i]->setToolTip(tip);
        }
        if (legendRoot) legendRoot->setVisible(!elevated());
        if (legendOkText) legendOkText->setText(isRoot ? "running as root" : helperReady ? "root access granted" : "no root");
    }

    // At startup: if memtest can't pin its memory, offer to give it CAP_IPC_LOCK (setcap through pkexec).
    void offerLockFix()
    {
        QSettings st("memtest", "memtest-gui");
        if (lockState != "missing" || st.value("skipLockFix").toBool()) return;
        QMessageBox box(QMessageBox::Question, "Memory pinning is off",
                        "memtest can't lock its test memory in RAM, so the kernel may swap parts of it out "
                        "and those parts would not be tested.\n\nFix it once by allowing memtest to lock memory? "
                        "This asks for your password.",
                        QMessageBox::NoButton, this);
        box.setInformativeText("Runs: setcap cap_ipc_lock+ep " + memtest);
        QPushButton *apply = box.addButton("Apply fix", QMessageBox::AcceptRole);
        box.addButton("Not now", QMessageBox::RejectRole);
        box.setDefaultButton(apply);
        box.setCheckBox(new QCheckBox("Don't ask again"));
        box.exec();
        if (box.checkBox()->isChecked()) st.setValue("skipLockFix", true);
        if (box.clickedButton() != apply) return;
        QStringList cmd = elevateCmd();
        auto p = new QProcess(this);
        p->setProcessChannelMode(QProcess::MergedChannels);
        connect(p, &QProcess::finished, this, [this, p](int code) {
            p->deleteLater();
            if (!busy()) loadTests();   // re-reads "memory lock:"
            if (code == 0 && lockState == "ok") log->add("PASS", "Memory pinning enabled · test memory stays in RAM");
            else log->add("WARN", "Memory pinning not enabled" + (code ? " (setcap failed or was cancelled)" : QString(" (is memtest on a nosuid mount?)")));
        });
        connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) { log->add("WARN", "Memory pinning not enabled: could not start " + p->program()); p->deleteLater(); }
        });
        log->add("INFO", "Asking for permission to enable memory pinning…");
        const QString prog = cmd.takeFirst();
        p->start(prog, cmd << "setcap" << "cap_ipc_lock+ep" << memtest);
    }

    // Ask once for root (pkexec password dialog); `revert` undoes the pick if access is refused.
    void requestRoot(std::function<void()> revert)
    {
        pendingReverts << revert;
        if (elevating) return;
        elevating = true;
        updateStart();
        log->add("INFO", "Asking for root access to switch page sizes…");
        QStringList cmd = elevateCmd();
        const QString prog = cmd.takeFirst();
        helper.start(prog, cmd << memtest << "--serve");
    }

    void helperGone(int code)
    {
        const bool wasReady = helperReady;
        helperReady = elevating = false;
        if (helperRun) {
            helperRun = false;
            finished(code, QProcess::CrashExit);
        }
        if (!wasReady) {
            for (auto &r : pendingReverts) r();
            log->add("WARN", code == -1 ? "Root access unavailable: could not start " + helper.program()
                                        : "Root access not granted · root-only page sizes stay locked");
        } else
            log->add("WARN", "Root helper exited · root-only page sizes need your password again");
        pendingReverts.clear();
        updateMarkers();
        updateStart();
    }

    QString pagesArg() const   // value for --pages; empty = let memtest decide
    {
        QStringList kb;
        if (rotate->isChecked()) {
            for (QCheckBox *c : pageChecks) if (c->isChecked()) kb << c->property("kb").toString() + "k";
        } else if (pageCombo->count())
            kb << pageCombo->currentData().toString() + "k";
        return kb.join(',');
    }

    void updateStart()
    {
        if (busy()) return;
        const bool sizes = !rotate->isChecked() || !pagesArg().isEmpty();
        start->setEnabled(!memtest.isEmpty() && !enabled.isEmpty() && sizes && !elevating);
        start->setToolTip(sizes ? "" : "Check at least one page size to rotate");
    }

    // ---------------------------------------------------------------- view
    void setTiles(int n)
    {
        while (tiles.size() > n) delete tiles.takeLast();
        while (tiles.size() < n) tiles << new TestTile(tiles.size());
        tileCols = 0;
        relayout();
    }

    void resizeEvent(QResizeEvent *e) override
    {
        QWidget::resizeEvent(e);
        relayout();
    }

    // Breakpoints: setup row wraps < 1000 px, status cards stack < 900 px, test grid 8 / 4 / 2 columns.
    void relayout()
    {
        const int w = width();
        const bool wide = w >= 1000;
        for (QWidget *f : { cfgField, modeField, cycField, (QWidget *)start, pagesBox }) setupGrid->removeWidget(f);
        for (int i = 0; i < 4; i++) setupGrid->setColumnStretch(i, 0);
        if (wide) {
            setupGrid->addWidget(cfgField, 0, 0);
            setupGrid->addWidget(modeField, 0, 1);
            setupGrid->addWidget(cycField, 0, 2);
            setupGrid->addWidget(start, 0, 3, Qt::AlignBottom);
            setupGrid->addWidget(pagesBox, 1, 0, 1, 4);
            setupGrid->setColumnStretch(0, 5);
            setupGrid->setColumnStretch(1, 2);
        } else {
            setupGrid->addWidget(cfgField, 0, 0, 1, 3);
            setupGrid->addWidget(modeField, 1, 0);
            setupGrid->addWidget(cycField, 1, 1);
            setupGrid->addWidget(start, 1, 2, Qt::AlignBottom);
            setupGrid->addWidget(pagesBox, 2, 0, 1, 3);
            setupGrid->setColumnStretch(0, 1);
        }
        int pc = w >= 1000 ? 9 : w >= 520 ? 5 : 3;   // page-size checkboxes per row
        if (pc != pageCols) {
            pageCols = pc;
            for (QCheckBox *c : pageChecks) pageGrid->removeWidget(c);
            for (int i = 0; i <= 9; i++) pageGrid->setColumnStretch(i, i == pc ? 1 : 0);
            for (int i = 0; i < pageChecks.size(); i++) pageGrid->addWidget(pageChecks[i], i / pc, i % pc);
        }
        statusRow->setDirection(w >= 900 ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom);
        int cols = w >= 1000 ? 8 : w >= 520 ? 4 : 2;
        if (cols != tileCols) {
            tileCols = cols;
            for (TestTile *t : tiles) tileGrid->removeWidget(t);
            for (int i = 0; i < 8; i++) tileGrid->setColumnStretch(i, i < cols ? 1 : 0);
            for (int i = 0; i < tiles.size(); i++) tileGrid->addWidget(tiles[i], i / cols, i % cols);
        }
    }

    void refresh()
    {
        const bool running = busy(), started = running || !result.isEmpty();
        const bool inCycle = started && cycle > 0, passedAll = result == "PASSED";
        const qint64 ms = started ? runClock.elapsed() : 0;
        const int cur = lastDone + 1;   // the step not yet finished by every thread

        // Progress is work done, not steps passed: each step weighs what it costs (memtest's `weights`: bytes swept
        // in cycle 1, measured durations after), and each thread reports how far it is into its step (`stepdone`).
        // Threads hold equal memory, so the mean over threads is the share of the cycle's work done.
        auto weight = [&](int s) { return weights.size() == steps && steps ? weights[s + 1] : 1.0; };
        auto stepPart = [&](int s) {   // share of step s done by all threads together
            if (passedAll || s <= lastDone) return 1.0;
            if (thrStep.isEmpty()) return 0.0;
            double sum = 0;
            for (int i = 0; i < thrStep.size(); i++)
                sum += thrStep[i] > s ? 1.0 : thrStep[i] == s && i < thrDone.size() ? thrDone[i] : 0.0;
            return sum / thrStep.size();
        };
        auto share = [&](const QVector<int> &runs) {   // weighted share of these steps done
            double w = 0, d = 0;
            for (int s : runs) { w += weight(s); d += weight(s) * stepPart(s); }
            if (w > 0) return d / w;
            for (int s : runs) d += stepPart(s);
            return runs.isEmpty() ? 0.0 : d / runs.size();
        };
        QVector<int> all;
        for (int s = -1; s < steps - 1; s++) all << s;
        double cyc = inCycle ? share(all) : 0;
        double f = !cycle ? 0 : runCycles ? (cycle - 1 + cyc) / runCycles : cyc;   // endless: this cycle

        // tests: each runs at the sequence positions where it appears. Test 0 (RefreshStable) checks and refills
        // the background around every block of every step, so its tile spans the whole cycle.
        int passed = 0, used = 0;
        for (int t = 0; t < tiles.size(); t++) {
            QVector<int> runs;
            if (t == 0) runs = all;
            else for (int s = 0; s < seq.size(); s++) if (seq[s] == t) runs << s;
            const bool on = t < enabled.size() && enabled[t];
            const long err = !inCycle ? 0 : running ? errNow[t] - errAtCycle[t] : errNow[t];   // this cycle; whole run once over
            QString name = QString("Test %1 · %2").arg(t, 2, 10, QChar('0')).arg(funcs[t]);
            if (!on || runs.isEmpty()) {
                tiles[t]->set("off", on ? "Not used" : "Disabled", 0, "—", err, err > 0,
                              name + (on ? " · not in the config's Test Sequence" : " · disabled in the config"));
                continue;
            }
            used++;
            int done = 0;
            double secs = 0;
            bool live = false;
            for (int s : runs) {
                const double part = inCycle ? stepPart(s) : 0;
                if (part >= 1) { done++; secs += stepEnd.value(s) - stepEnd.value(s - 1, 0.0); }
                else live |= running && inCycle && (part > 0 || thrStep.contains(s));   // some threads past it: in progress
            }
            if (live) secs += stepClock.elapsed() / 1000.0;
            const double p = inCycle ? share(runs) : 0;
            const QString runsTxt = t == 0 ? " · background check around every block of every step"
                                  : runs.size() > 1 ? QString(" · runs %1 times per cycle").arg(runs.size()) : "";
            const char *state = err ? "failed" : live ? "running" : done == runs.size() ? "passed" : done ? "partial" : "queued";
            QString st = err ? QString("Failed · %1 err").arg(err)
                       : live ? QString("Running · %1%").arg(int(p * 100))
                       : done == runs.size() ? "Passed" : done ? QString("%1 / %2 runs").arg(done).arg(runs.size()) : "Queued";
            passed += !err && done == runs.size();
            tiles[t]->set(state, st, err && !done ? 1 : p, done || live ? mss(secs) : "—", err, done || live || err, name + runsTxt);
        }
        testCount->setText(QString("%1 tests loaded").arg(tiles.size()));
        testsFrom->setText(cfg->count() ? "from " + cfg->currentText() : "");
        testsNote->setText(inCycle ? QString("%1 / %2 this cycle").arg(passed).arg(used) : QString("0 / %1").arg(used));

        // header
        setState(pillDot, "state", running ? "active" : "idle");
        pillText->setText(running ? "Running" : "Idle");

        // start/stop
        if (start->isEnabled()) start->setText(running ? "Stop test" : "Start test");
        start->setIcon(Theme::icon(running ? "stop" : "play", running ? "ERR_TEXT" : "BG"));
        start->setIconSize(QSize(14, 14));
        setState(start, "running", running);

        // status card
        QString cycText = !cycle ? "Not started"
                          : runCycles ? QString("Cycle %1 of %2").arg(cycle).arg(runCycles)
                                      : QString("Cycle %1 · endless").arg(cycle);
        overline->setText(cycText.toUpper());
        QString health = totalErrors ? QString("%1 error(s)").arg(totalErrors) : "all threads healthy";
        bool working = inCycle && (lastDone > -2 || std::any_of(thrStep.begin(), thrStep.end(), [](int s) { return s >= -1; }));
        if (running) {
            title->setText(working ? "Testing memory" : "Preparing memory");
            if (!working) subtitle->setText("Allocating and locking memory · " + health);
            else
                subtitle->setText(QString("Test %1 · step %2 of %3 · %4 of %5 passed this cycle")
                                      .arg(testOf(cur), 2, 10, QChar('0')).arg(cur + 2).arg(steps).arg(passed).arg(used));
        } else if (!result.isEmpty()) {
            title->setText(result == "PASSED" ? "Test passed" : result == "STOPPED" ? "Test stopped" : result == "CRASHED" ? "Test crashed" : result == "ABORTED" ? "Test aborted" : "Test failed");
            subtitle->setText(QString("%1 · %2 error(s) · %3").arg(cycText, QString::number(totalErrors), cfg->currentText()));
        } else {
            title->setText("Ready");
            subtitle->setText("Pick a config and press Start test.");
        }
        pct->setText(QString("%1%").arg(int(f * 100)));
        bar->setValue(int(f * 1000));
        if (runCycles || !started) segments->set(started ? runCycles : cycles->v ? cycles->v : 1, passedAll ? runCycles : qMax(cycle - 1, 0), running ? cycle - 1 : -1);
        else segments->set(qMax(cycle, 1), qMax(cycle - 1, 0), running ? cycle - 1 : -1);
        elapsed->setText(started ? hms(ms) : "—");
        remaining->setText(running && runCycles && f > 0.01 ? "≈ " + hms(qint64(ms * (1 - f) / f)) : "—");
        memory->setText(!memMB ? "—" : QString("%1 GB%2").arg(memMB / 1024.0, 0, 'f', 1).arg(pages.isEmpty() ? "" : " · " + pages + " pages"));

        // errors card
        errCount->setText(QString::number(totalErrors));
        setState(errCard, "bad", totalErrors > 0);
        shield->setPixmap(Theme::icon("shield-check", totalErrors ? "ERR_TEXT" : "SUCCESS").pixmap(22, 22));
        errNote->setText(totalErrors ? QString("%1 error(s) detected · see the log").arg(totalErrors)
                         : !started ? "Errors will appear here"
                         : running ? "No errors detected so far" : "No errors detected");
    }

    ~Window() override
    {
        if (helper.state() != QProcess::NotRunning) {   // a root process can't be killed from here: close its stdin
            helper.closeWriteChannel();
            helper.waitForFinished(10000);
        }
    }

    void closeEvent(QCloseEvent *e) override
    {
        if (busy() && QMessageBox::question(this, "Test running", "Stop the memory test and quit?") != QMessageBox::Yes)
            return e->ignore();
        if (proc.state() != QProcess::NotRunning) {
            proc.kill();   // the test only holds its own memory; the kernel frees it
            proc.waitForFinished(3000);
        }
        if (helper.state() != QProcess::NotRunning) {   // closing its stdin stops the run (THP settings restored)
            helper.closeWriteChannel();
            helper.waitForFinished(10000);
        }
        e->accept();
    }
};

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    for (const QString &f : QDir(":/fonts").entryList({ "*.ttf" })) QFontDatabase::addApplicationFont(":/fonts/" + f);
    QFont ui("Inter");
    ui.setFamilies({ "Inter", "sans-serif" });
    ui.setPixelSize(14);
    app.setFont(ui);
    app.setStyle("Fusion");
    app.setStyleSheet(Theme::styleSheet());
    Window w;
    w.show();
    const bool selftest = argc == 3 && QString(argv[1]) == "--selftest";
    if (!selftest) QTimer::singleShot(0, &w, [&w] { w.offerLockFix(); });

    if (selftest) {   // real 3-cycle 64 MB run, screenshots in <dir>
        QDir dir(argv[2]);
        w.extraArgs = { "--mem", "64" };
        w.cycles->setValue(3);
        auto shot = [&w, dir](const char *name) {
            if (!w.grab().save(dir.filePath(name))) printf("screenshot failed: %s\n", name);
        };
        w.resize(1280, 1100);
        const bool rootTest = qEnvironmentVariableIsSet("MEMTEST_ELEVATE");
        QTimer::singleShot(500, &w, [&w, shot, rootTest] {
            shot("idle.png");
            if (rootTest && w.lockState == "missing") {   // accept the startup prompt: setcap through MEMTEST_ELEVATE
                QTimer::singleShot(300, &w, [shot] {
                    auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                    if (!box) return;
                    box->grab().save(QDir(qEnvironmentVariable("MEMTEST_SHOTS")).filePath("lock-prompt.png"));
                    for (QAbstractButton *b : box->buttons()) if (b->text() == "Apply fix") b->click();
                });
                w.offerLockFix();
            }
            w.rotate->setChecked(true);   // rotate the rootless sizes (2 MB, 4 KB)
            shot("idle-rotate.png");
            if (rootTest) w.pageChecks[1]->setChecked(true);   // 1 MB: needs root, so this asks for it
            auto go = new QTimer(&w);
            QObject::connect(go, &QTimer::timeout, &w, [&w, go, shot, rootTest] {
                if (rootTest && (!w.helperReady || w.lockState != "ok")) return;   // wait for the root helper and setcap
                go->stop();
                if (rootTest) shot("idle-root.png");
                w.run();
            });
            go->start(200);
        });
        auto poll = new QTimer(&w);
        QObject::connect(poll, &QTimer::timeout, &w, [&w, shot, poll] {   // mid-cycle 2: some passed, one running
            if (w.cycle == 2 && w.lastDone >= 8) { w.refresh(); shot("running.png"); poll->stop(); }
        });
        poll->start(100);
        w.onFinished = [&w, &app, shot, rootTest] {
            QTimer::singleShot(300, &w, [&w, &app, shot, rootTest] {
                shot("done.png");
                int passed = 0, off = 0;
                for (TestTile *t : w.tiles) { passed += t->status->text() == "Passed"; off += t->property("state") == "off"; }
                w.resize(820, 1700);
                QTimer::singleShot(400, &w, [&w, &app, shot, passed, off, rootTest] {
                    shot("narrow.png");
                    bool ok = w.result == "PASSED" && w.cycle == 3 && w.tiles.size() == 16 && passed + off == 16 &&
                              w.log->text().contains("4 KB pages") && w.pageSizes.size() > 1 &&
                              (!rootTest || (w.log->text().contains("Cycle 2 · 1 MB pages (100% of memory)") &&
                                             w.lockState == "ok")) &&
                              w.log->text().contains("Test passed") && w.pct->text() == "100%";
                    printf("selftest %s: result %s, cycle %d, %d tests (%d passed, %d not run), pct %s\n", ok ? "ok" : "FAILED",
                           qPrintable(w.result), w.cycle, int(w.tiles.size()), passed, off, qPrintable(w.pct->text()));
                    if (!ok) printf("lock: %s\nlog:\n%s\n", qPrintable(w.lockState), qPrintable(w.log->text()));
                    int other = w.cfg->findText("Default", Qt::MatchStartsWith);   // another config rebuilds the tiles
                    if (other >= 0) {
                        w.cfg->setCurrentIndex(other);
                        bool rebuilt = w.tiles.size() == 6 && w.testCount->text() == "6 tests loaded";
                        printf("config switch to %s: %d tiles %s\n", qPrintable(w.cfg->currentText()), int(w.tiles.size()), rebuilt ? "ok" : "FAILED");
                        ok = ok && rebuilt;
                    }
                    app.exit(ok ? 0 : 1);
                });
            });
        };
    }
    return app.exec();
}
