/*
  Copyright (c) 2026 Schildkroet

  This file is part of cangaroo.

  cangaroo is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 2 of the License, or
  (at your option) any later version.

  cangaroo is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with cangaroo.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "GenericCanSetupPage.h"
#include "ui_GenericCanSetupPage.h"
#include "core/Backend.h"
#include "driver/BusInterface.h"
#include "core/MeasurementInterface.h"
#include "window/SetupDialog/SetupDialog.h"
#include <QAbstractItemView>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QList>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringList>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QVector>
#include <QtAlgorithms>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace {

struct BitTimingOption
{
    uint32_t brp;
    uint32_t tseg1;
    uint32_t tseg2;
    uint32_t totalTq;
    double samplePoint;
};

QString formatBitrate(unsigned bitrate)
{
    const unsigned unit = bitrate >= 1000000u ? 1000000u
                        : bitrate >= 1000u ? 1000u : 1u;
    const QString suffix = bitrate >= 1000000u ? QStringLiteral("Mbit/s")
                         : bitrate >= 1000u ? QStringLiteral("kbit/s")
                         : QStringLiteral("bit/s");

    if (bitrate % unit == 0) {
        return QStringLiteral("%1 %2").arg(bitrate / unit).arg(suffix);
    }

    QString value = QString::number(static_cast<double>(bitrate) / unit, 'f', 3);
    while (value.endsWith(QLatin1Char('0'))) {
        value.chop(1);
    }
    if (value.endsWith(QLatin1Char('.'))) {
        value.chop(1);
    }
    return QStringLiteral("%1 %2").arg(value, suffix);
}

unsigned recommendedSamplePoint(uint32_t bitrate, bool dataPhase)
{
    // Sample points use tenths of a percent; unlisted rates default to 80%.
    if (dataPhase) {
        switch (bitrate) {
        case 2000000u:
        case 4000000u:
        case 8000000u:
            return 800;
        case 5000000u:
            return 750;
        case 10000000u:
            return 875;
        default:
            return 800;
        }
    }

    switch (bitrate) {
    case 1000000u:
        return 750;
    case 800000u:
    case 200000u:
        return 800;
    case 500000u:
        return 813;
    case 125000u:
        return 875;
    case 100000u:
        return 850;
    default:
        return 800;
    }
}

struct BitTimingLimits
{
    uint32_t minTseg1;
    uint32_t maxTseg1;
    uint32_t minTseg2;
    uint32_t maxTseg2;
    uint32_t maxBrp;
};

BitTimingLimits bitTimingLimits(bool dataPhase)
{
    return dataPhase
        ? BitTimingLimits{1u, 32u, 1u, 16u, 32u}
        : BitTimingLimits{2u, 255u, 2u, 128u, 255u};
}

QVector<BitTimingOption> findBitTimingOptions(uint32_t clockHz, uint32_t bitrate,
                                              bool dataPhase)
{
    QVector<BitTimingOption> options;
    if (clockHz == 0 || bitrate == 0) {
        return options;
    }

    const BitTimingLimits limits = bitTimingLimits(dataPhase);
    const uint64_t minTq = 1u + limits.minTseg1 + limits.minTseg2;
    const uint64_t maxTq = 1u + limits.maxTseg1 + limits.maxTseg2;

    for (uint32_t brp = 1; brp <= limits.maxBrp; ++brp) {
        const uint64_t denominator = static_cast<uint64_t>(bitrate) * brp;
        if (clockHz % denominator != 0) {
            continue;
        }
        const uint64_t totalTq = clockHz / denominator;
        if (totalTq < minTq || totalTq > maxTq) {
            continue;
        }

        const uint32_t maxAtThisRate = static_cast<uint32_t>(std::min<uint64_t>(
            limits.maxTseg1, totalTq - 1u - limits.minTseg2));
        for (uint32_t tseg1 = limits.minTseg1; tseg1 <= maxAtThisRate; ++tseg1) {
            const uint32_t tseg2 = static_cast<uint32_t>(totalTq - 1u - tseg1);
            if (tseg2 < limits.minTseg2 || tseg2 > limits.maxTseg2) {
                continue;
            }
            const double samplePoint =
                100.0 * (1.0 + tseg1) / static_cast<double>(totalTq);
            if (dataPhase && samplePoint <= 50.0) {
                continue;
            }
            options.append({
                brp, tseg1, tseg2, static_cast<uint32_t>(totalTq), samplePoint
            });
        }
    }

    std::sort(options.begin(), options.end(), [](const BitTimingOption &a, const BitTimingOption &b) {
        if (a.samplePoint != b.samplePoint) return a.samplePoint < b.samplePoint;
        if (a.brp != b.brp) return a.brp < b.brp;
        return a.tseg1 < b.tseg1;
    });
    return options;
}

bool findExactPrescaler(uint32_t clockHz, uint32_t bitrate, uint32_t tseg1,
                        uint32_t tseg2, bool dataPhase, uint32_t &brp)
{
    const BitTimingLimits limits = bitTimingLimits(dataPhase);
    if (clockHz == 0 || bitrate == 0
        || tseg1 < limits.minTseg1 || tseg1 > limits.maxTseg1
        || tseg2 < limits.minTseg2 || tseg2 > limits.maxTseg2) {
        return false;
    }

    const uint64_t totalTq = 1u + tseg1 + tseg2;
    const uint64_t denominator = static_cast<uint64_t>(bitrate) * totalTq;
    if (denominator == 0 || clockHz % denominator != 0) {
        return false;
    }
    if (dataPhase
        && 100u * (1u + tseg1) <= 50u * (1u + tseg1 + tseg2)) {
        return false;
    }

    brp = static_cast<uint32_t>(clockHz / denominator);
    return brp > 0 && brp <= limits.maxBrp;
}

bool hasValidTimingSegments(uint32_t timing, uint32_t sjw, bool dataPhase)
{
    const uint32_t tseg1 = (timing >> 8) & 0xFFu;
    const uint32_t tseg2 = timing & 0xFFu;
    const BitTimingLimits limits = bitTimingLimits(dataPhase);
    return tseg1 >= limits.minTseg1 && tseg1 <= limits.maxTseg1
        && tseg2 >= limits.minTseg2 && tseg2 <= limits.maxTseg2
        && sjw > 0 && sjw <= tseg2;
}

uint32_t calculateSamplePoint(uint32_t tseg1, uint32_t tseg2)
{
    const uint32_t totalTq = 1u + tseg1 + tseg2;
    return static_cast<uint32_t>(std::lround(
        1000.0 * (1u + tseg1) / static_cast<double>(totalTq)));
}

void arrangeUserTimingPanel(QWidget *panel, QCheckBox *customBox,
                            QLabel *tseg1Label, QSpinBox *tseg1Box,
                            QLabel *tseg2Label, QSpinBox *tseg2Box,
                            QLabel *sjwLabel, QSpinBox *sjwBox,
                            QLabel *samplePointLabel, QLabel *samplePointValue)
{
    const int panelY = panel->y();
    delete panel->layout();
    customBox->setParent(panel->parentWidget());
    customBox->setGeometry(9, panelY - 22, 220, 24);

    auto *layout = new QHBoxLayout(panel);
    layout->setContentsMargins(4, 4, 8, 4);
    layout->setSpacing(2);
    layout->addWidget(tseg1Label);
    layout->addWidget(tseg1Box);
    layout->addSpacing(4);
    layout->addWidget(tseg2Label);
    layout->addWidget(tseg2Box);
    layout->addSpacing(4);
    layout->addWidget(sjwLabel);
    layout->addWidget(sjwBox);
    layout->addSpacing(6);
    layout->addWidget(samplePointLabel);
    layout->addWidget(samplePointValue);
    layout->addStretch();
}

class BitTimingDialog final : public QDialog
{
public:
    BitTimingDialog(QWidget *parent, uint32_t clockHz, uint32_t bitrate,
                    bool dataPhase, uint32_t initialSamplePoint,
                    uint32_t initialSjw, uint32_t initialTiming)
        : QDialog(parent), _sjwBox(new QComboBox(this))
    {
        setWindowTitle(tr("Bit Timing Configuration %1 @ %2 MHz")
            .arg(formatBitrate(bitrate))
            .arg(static_cast<double>(clockHz) / 1000000.0, 0, 'g', 6));
        resize(620, 420);

        auto *layout = new QVBoxLayout(this);
        _table = new QTableWidget(this);
        _table->setColumnCount(6);
        _table->setHorizontalHeaderLabels({
            tr("Sample Point"), tr("Prescaler"), tr("TSEG1"),
            tr("TSEG2"), tr("tq"), tr("Nq")
        });
        _table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        _table->setSelectionBehavior(QAbstractItemView::SelectRows);
        _table->setSelectionMode(QAbstractItemView::SingleSelection);
        _table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        _table->verticalHeader()->hide();
        layout->addWidget(_table);

        auto *sjwLayout = new QHBoxLayout();
        sjwLayout->addWidget(new QLabel(tr("Sync Jump Width:"), this));
        _sjwBox->setMinimumWidth(90);
        sjwLayout->addWidget(_sjwBox);
        sjwLayout->addStretch();
        layout->addLayout(sjwLayout);

        auto *buttons = new QDialogButtonBox(
            QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(_table, &QTableWidget::currentCellChanged, this,
                [this](int currentRow) { updateSjwOptions(currentRow); });

        QVector<BitTimingOption> options =
            findBitTimingOptions(clockHz, bitrate, dataPhase);

        uint32_t selectedRow = 0;
        double bestScore = std::numeric_limits<double>::max();
        const uint32_t initialBrp = (initialTiming >> 16) & 0xFFu;
        const uint32_t initialTseg1 = (initialTiming >> 8) & 0xFFu;
        const uint32_t initialTseg2 = initialTiming & 0xFFu;
        for (int i = 0; i < options.size(); ++i) {
            const auto &option = options.at(i);
            double score = std::abs(option.samplePoint - initialSamplePoint / 10.0);
            if (initialBrp != 0 && option.brp == initialBrp
                && option.tseg1 == initialTseg1 && option.tseg2 == initialTseg2) {
                score = -1.0;
            }
            if (score < bestScore) {
                bestScore = score;
                selectedRow = static_cast<uint32_t>(i);
            }
        }

        _table->setRowCount(options.size());
        for (int row = 0; row < options.size(); ++row) {
            const auto &option = options.at(row);
            const double tqNs = static_cast<double>(option.brp) * 1000000000.0 / clockHz;
            const QString tqText = QString::number(tqNs, 'g', 6);
            const double displayedSamplePoint = std::floor(option.samplePoint * 10.0 + 0.5) / 10.0;
            const QStringList values = {
                QStringLiteral("%1 %").arg(displayedSamplePoint, 0, 'f', 1),
                QString::number(option.brp),
                QString::number(option.tseg1),
                QString::number(option.tseg2),
                QStringLiteral("%1 ns").arg(tqText),
                QString::number(option.totalTq)
            };
            for (int column = 0; column < values.size(); ++column) {
                _table->setItem(row, column, new QTableWidgetItem(values.at(column)));
            }
        }

        _options = std::move(options);
        if (!_options.isEmpty()) {
            _table->setCurrentCell(static_cast<int>(selectedRow), 0);
            _table->selectRow(static_cast<int>(selectedRow));
            const uint32_t maxSjw = _options.at(selectedRow).tseg2;
            updateSjwOptions(static_cast<int>(selectedRow));
            const int sjwIndex = _sjwBox->findData(std::min(initialSjw, maxSjw));
            _sjwBox->setCurrentIndex(sjwIndex >= 0 ? sjwIndex : 0);
        } else {
            _sjwBox->setEnabled(false);
            buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
        }
    }

    bool selectedTiming(BitTimingOption &option, uint32_t &sjw) const
    {
        const int row = _table->currentRow();
        if (row < 0 || row >= _options.size()) {
            return false;
        }
        option = _options.at(row);
        sjw = _sjwBox->currentData().toUInt();
        return sjw > 0;
    }

private:
    void updateSjwOptions(int row)
    {
        if (row < 0 || row >= _options.size()) {
            return;
        }
        const uint32_t previous = _sjwBox->currentData().toUInt();
        const uint32_t maxSjw = _options.at(row).tseg2;
        _sjwBox->clear();
        for (uint32_t sjw = 1; sjw <= maxSjw; ++sjw) {
            _sjwBox->addItem(QString::number(sjw), sjw);
        }
        const int index = _sjwBox->findData(std::min(previous, maxSjw));
        _sjwBox->setCurrentIndex(index >= 0 ? index : 0);
    }

    QTableWidget *_table{nullptr};
    QComboBox *_sjwBox{nullptr};
    QVector<BitTimingOption> _options;
};

}

GenericCanSetupPage::GenericCanSetupPage(QWidget *parent) :
    QWidget(parent),
    ui(new Ui::GenericCanSetupPage),
    _mi(0),
    _enable_ui_updates(false)
{
    ui->setupUi(this);
    arrangeUserTimingPanel(
        ui->nominalUserTimingPanel, ui->cbUserCustomTiming,
        ui->laUserTseg1Label, ui->sbUserTseg1,
        ui->laUserTseg2Label, ui->sbUserTseg2,
        ui->laUserSjwLabel, ui->sbUserSjw,
        ui->laUserSamplePointLabel, ui->laUserSamplePoint);
    arrangeUserTimingPanel(
        ui->fdUserTimingPanel, ui->cbUserCustomFdTiming,
        ui->laUserFdTseg1Label, ui->sbUserFdTseg1,
        ui->laUserFdTseg2Label, ui->sbUserFdTseg2,
        ui->laUserFdSjwLabel, ui->sbUserFdSjw,
        ui->laUserFdSamplePointLabel, ui->laUserFdSamplePoint);
    connect(ui->cbCanMode, &QComboBox::currentIndexChanged, this, [this]() { updateUI(); });
    connect(ui->cbBitrate, &QComboBox::currentIndexChanged, this, [this]() { updateUI(); });
    connect(ui->cbSamplePoint, &QComboBox::currentIndexChanged, this, [this]() { updateUI(); });
    connect(ui->cbBitrateFD, &QComboBox::currentIndexChanged, this, [this]() { updateUI(); });
    connect(ui->cbSamplePointFD, &QComboBox::currentIndexChanged, this, [this]() { updateUI(); });
    connect(ui->btnNominalTiming, &QPushButton::clicked, this,
            [this]() { openBitTimingDialog(false); });
    connect(ui->btnDataTiming, &QPushButton::clicked, this,
            [this]() { openBitTimingDialog(true); });
    connect(ui->cbUserCustomTiming, &QCheckBox::stateChanged, this,
            [this]() { updateUserTiming(false); });
    connect(ui->cbUserCustomFdTiming, &QCheckBox::stateChanged, this,
            [this]() { updateUserTiming(true); });
    connect(ui->sbUserTseg1, QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this]() { updateUserTiming(false); });
    connect(ui->sbUserTseg2, QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this]() { updateUserTiming(false); });
    connect(ui->sbUserSjw, QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this]() { updateUserTiming(false); });
    connect(ui->sbUserFdTseg1, QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this]() { updateUserTiming(true); });
    connect(ui->sbUserFdTseg2, QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this]() { updateUserTiming(true); });
    connect(ui->sbUserFdSjw, QOverload<int>::of(&QSpinBox::valueChanged), this,
            [this]() { updateUserTiming(true); });

    connect(ui->cbConfigOS, &QCheckBox::stateChanged, this, [this]() { updateUI(); });
    connect(ui->cbListenOnly, &QCheckBox::stateChanged, this, [this]() { updateUI(); });
    connect(ui->cbOneShot, &QCheckBox::stateChanged, this, [this]() { updateUI(); });
    connect(ui->cbTripleSampling, &QCheckBox::stateChanged, this, [this]() { updateUI(); });
    connect(ui->cbAutoRestart, &QCheckBox::stateChanged, this, [this]() { updateUI(); });

}

GenericCanSetupPage::~GenericCanSetupPage()
{
    delete ui;
}

void GenericCanSetupPage::onSetupDialogCreated(SetupDialog &dlg)
{
    dlg.addPage(this);
    connect(&dlg, &SetupDialog::onShowInterfacePage, this, &GenericCanSetupPage::onShowInterfacePage);
}

void GenericCanSetupPage::onShowInterfacePage(SetupDialog &dlg, MeasurementInterface *mi)
{
    if (mi->busType() != BusType::CAN)
        return;

    _mi = mi;
    BusInterface *intf = backend().getInterfaceById(_mi->busInterface());

    _enable_ui_updates = false;

    ui->laDriver->setText(intf->getDriver()->getName());
    ui->laInterface->setText(QString("%1 - [ID: %2]").arg(intf->getName()).arg(intf->getId()));
    ui->laInterfaceDetails->setText(intf->getDetailsStr());

    const uint32_t capabilities = intf->getCapabilities();
    const bool canFdSupported = (capabilities & BusInterface::capability_canfd) != 0;
    ui->cbCanMode->clear();
    ui->cbCanMode->addItem(tr("CAN"), false);
    ui->cbCanMode->addItem(tr("CAN FD"), true);
    ui->cbCanMode->setCurrentIndex(ui->cbCanMode->findData(canFdSupported && _mi->isCanFD()));

    fillBitratesList(intf, _mi->bitrate());
    fillFdBitrate(intf, _mi->fdBitrate());
    _mi->setBitrate(ui->cbBitrate->currentData().toUInt());
    _mi->setFdBitrate(ui->cbBitrateFD->currentData().toUInt());
    initializeUserTiming(false);
    initializeUserTiming(true);
    fillSamplePointsForBitrate(intf, _mi->bitrate(), _mi->samplePoint());
    fillSamplePointsForFdBitrate(intf, _mi->fdBitrate(), _mi->fdSamplePoint());

    ui->cbConfigOS->setChecked(!_mi->doConfigure());
    ui->cbListenOnly->setChecked(_mi->isListenOnlyMode());
    ui->cbOneShot->setChecked(_mi->isOneShotMode());
    ui->cbTripleSampling->setChecked(_mi->isTripleSampling());
    ui->cbAutoRestart->setChecked(_mi->doAutoRestart());

    disenableUI(_mi->doConfigure());
    dlg.displayPage(this);

    _enable_ui_updates = true;

    // Sync MI from the actual combo state. The fill functions may have snapped
    // combos to different values (e.g. a saved SP that is not valid for the
    // selected bitrate, or fdBitrate==0 defaulting to the first available entry).
    // Without this sync, opening the dialog and clicking OK without touching
    // anything would preserve the stale values in _mi.
    _mi->setBitrate(ui->cbBitrate->currentData().toUInt());
    if (!_mi->isCustomBitrate()) {
        _mi->setSamplePoint(ui->cbSamplePoint->currentData().toUInt());
    }
    _mi->setFdBitrate(ui->cbBitrateFD->currentData().toUInt());
    if (!_mi->isCustomFdBitrate()) {
        _mi->setFdSamplePoint(ui->cbSamplePointFD->currentData().toUInt());
    }
    _mi->setCanFD(ui->cbCanMode->currentData().toBool());
}

void GenericCanSetupPage::updateUI()
{
    if (_enable_ui_updates && (_mi!=0)) {
        BusInterface *intf = backend().getInterfaceById(_mi->busInterface());
        const unsigned previousBitrate = _mi->bitrate();
        const unsigned previousFdBitrate = _mi->fdBitrate();
        const bool nominalBitrateChanged =
            ui->cbBitrate->currentData().toUInt() != previousBitrate;

        _enable_ui_updates = false;

        if (nominalBitrateChanged) {
            ui->cbUserCustomTiming->setChecked(false);
            _mi->setCustomBitrateEn(false);
            _mi->setCustomBitrate(0x023407);
            _mi->setSjw(1);

            fillFdBitrate(intf, ui->cbBitrateFD->currentData().toUInt());
        }

        const bool dataBitrateChanged =
            ui->cbBitrateFD->currentData().toUInt() != previousFdBitrate;
        if (dataBitrateChanged) {
            ui->cbUserCustomFdTiming->setChecked(false);
            _mi->setCustomFdBitrateEn(false);
            _mi->setCustomFdBitrate(0x011508);
            _mi->setFdSjw(1);
        }

        _mi->setDoConfigure(!ui->cbConfigOS->isChecked());
        _mi->setListenOnlyMode(ui->cbListenOnly->isChecked());
        _mi->setOneShotMode(ui->cbOneShot->isChecked());
        _mi->setTripleSampling(ui->cbTripleSampling->isChecked());
        _mi->setAutoRestart(ui->cbAutoRestart->isChecked());
        _mi->setBitrate(ui->cbBitrate->currentData().toUInt());
        if (!_mi->isCustomBitrate()) {
            _mi->setSamplePoint(ui->cbSamplePoint->currentData().toUInt());
        }
        _mi->setFdBitrate(ui->cbBitrateFD->currentData().toUInt());
        if (!_mi->isCustomFdBitrate()) {
            _mi->setFdSamplePoint(ui->cbSamplePointFD->currentData().toUInt());
        }
        _mi->setCanFD(ui->cbCanMode->currentData().toBool());

        disenableUI(_mi->doConfigure());
        unsigned nominalSamplePoint = _mi->isCustomBitrate()
            ? _mi->samplePoint()
            : ui->cbSamplePoint->currentData().toUInt();
        if (nominalBitrateChanged) {
            nominalSamplePoint = recommendedSamplePoint(
                ui->cbBitrate->currentData().toUInt(), false);
        }
        unsigned dataSamplePoint = _mi->isCustomFdBitrate()
            ? _mi->fdSamplePoint()
            : ui->cbSamplePointFD->currentData().toUInt();
        if (dataBitrateChanged) {
            dataSamplePoint = recommendedSamplePoint(
                ui->cbBitrateFD->currentData().toUInt(), true);
        }
        fillSamplePointsForBitrate(
            intf,
            ui->cbBitrate->currentData().toUInt(),
            nominalSamplePoint
        );
        fillSamplePointsForFdBitrate(
            intf,
            ui->cbBitrateFD->currentData().toUInt(),
            dataSamplePoint
        );

        // Re-read SP values after the fill functions may have snapped the combos
        // to a different entry (e.g. when the bitrate changed and the previous SP
        // is not available at the new bitrate).
        if (!_mi->isCustomBitrate()) {
            _mi->setSamplePoint(ui->cbSamplePoint->currentData().toUInt());
        }
        if (!_mi->isCustomFdBitrate()) {
            _mi->setFdSamplePoint(ui->cbSamplePointFD->currentData().toUInt());
        }

        _enable_ui_updates = true;
        if (nominalBitrateChanged) {
            updateUserTiming(false);
        }
        if (dataBitrateChanged) {
            updateUserTiming(true);
        }
    }
}

void GenericCanSetupPage::initializeUserTiming(bool dataPhase)
{
    const uint32_t clockHz =
        backend().getInterfaceById(_mi->busInterface())->getCanClockFrequency();
    const uint32_t bitrate = dataPhase ? _mi->fdBitrate() : _mi->bitrate();
    const bool savedCustom = dataPhase ? _mi->isCustomFdBitrate() : _mi->isCustomBitrate();
    const uint32_t savedTiming = dataPhase ? _mi->customFdBitrate() : _mi->customBitrate();
    const uint32_t savedSjw = dataPhase ? _mi->fdSjw() : _mi->sjw();
    const uint32_t savedSamplePoint = dataPhase ? _mi->fdSamplePoint() : _mi->samplePoint();
    QSpinBox *tseg1Box = dataPhase ? ui->sbUserFdTseg1 : ui->sbUserTseg1;
    QSpinBox *tseg2Box = dataPhase ? ui->sbUserFdTseg2 : ui->sbUserTseg2;
    QSpinBox *sjwBox = dataPhase ? ui->sbUserFdSjw : ui->sbUserSjw;
    QCheckBox *customBox = dataPhase ? ui->cbUserCustomFdTiming : ui->cbUserCustomTiming;
    QLabel *samplePointLabel = dataPhase ? ui->laUserFdSamplePoint : ui->laUserSamplePoint;
    const BitTimingLimits limits = bitTimingLimits(dataPhase);

    if (clockHz == 0 || bitrate == 0) {
        QSignalBlocker blockCustom(customBox);
        customBox->setChecked(savedCustom);
        samplePointLabel->setToolTip(QString());
        samplePointLabel->setText(dataPhase
            ? CanTiming::getSamplePointFDStr(savedSamplePoint)
            : CanTiming::getSamplePointStr(savedSamplePoint));
        return;
    }

    tseg1Box->setRange(static_cast<int>(limits.minTseg1), static_cast<int>(limits.maxTseg1));
    tseg2Box->setRange(static_cast<int>(limits.minTseg2), static_cast<int>(limits.maxTseg2));
    sjwBox->setRange(1, static_cast<int>(limits.maxTseg2));

    uint32_t tseg1 = limits.minTseg1;
    uint32_t tseg2 = limits.minTseg2;
    uint32_t sjw = 1;
    const bool useSavedTiming = savedCustom
        && hasValidTimingSegments(savedTiming, savedSjw, dataPhase);
    if (useSavedTiming) {
        tseg1 = (savedTiming >> 8) & 0xFFu;
        tseg2 = savedTiming & 0xFFu;
        sjw = savedSjw;
        uint32_t brp = 0;
        findExactPrescaler(clockHz, bitrate, tseg1, tseg2, dataPhase, brp);
        const uint32_t correctedTiming = (brp << 16) | (tseg1 << 8) | tseg2;
        if (dataPhase) {
            _mi->setCustomFdBitrate(correctedTiming);
        } else {
            _mi->setCustomBitrate(correctedTiming);
        }
    } else {
        const QVector<BitTimingOption> options =
            findBitTimingOptions(clockHz, bitrate, dataPhase);
        if (!options.isEmpty()) {
            const double targetSamplePoint = savedSamplePoint / 10.0;
            const BitTimingOption *closest = &options.first();
            for (const BitTimingOption &option : options) {
                if (std::abs(option.samplePoint - targetSamplePoint)
                    < std::abs(closest->samplePoint - targetSamplePoint)) {
                    closest = &option;
                }
            }
            tseg1 = closest->tseg1;
            tseg2 = closest->tseg2;
        }
        if (savedCustom) {
            if (dataPhase) {
                _mi->setCustomFdBitrateEn(false);
            } else {
                _mi->setCustomBitrateEn(false);
            }
        }
    }

    {
        const QSignalBlocker blockTseg1(tseg1Box);
        const QSignalBlocker blockTseg2(tseg2Box);
        const QSignalBlocker blockSjw(sjwBox);
        const QSignalBlocker blockCustom(customBox);
        tseg1Box->setValue(static_cast<int>(tseg1));
        tseg2Box->setValue(static_cast<int>(tseg2));
        sjwBox->setMaximum(static_cast<int>(tseg2));
        sjwBox->setValue(static_cast<int>(sjw));
        customBox->setChecked(useSavedTiming);
    }

    const uint32_t samplePoint = calculateSamplePoint(tseg1, tseg2);
    uint32_t brp = 0;
    const bool validTiming = sjw <= tseg2
        && findExactPrescaler(clockHz, bitrate, tseg1, tseg2, dataPhase, brp);
    if (useSavedTiming) {
        if (dataPhase) {
            _mi->setFdSamplePoint(samplePoint);
        } else {
            _mi->setSamplePoint(samplePoint);
        }
    }
    QString displayedSamplePoint = dataPhase
        ? CanTiming::getSamplePointFDStr(samplePoint)
        : CanTiming::getSamplePointStr(samplePoint);
    if (!validTiming) {
        displayedSamplePoint += QStringLiteral(" !");
        samplePointLabel->setToolTip(
            tr("These segments cannot generate the selected bitrate."));
    } else {
        samplePointLabel->setToolTip(QString());
    }
    samplePointLabel->setText(displayedSamplePoint);
}

void GenericCanSetupPage::updateUserTiming(bool dataPhase)
{
    if (!_enable_ui_updates || !_mi) {
        return;
    }

    BusInterface *intf = backend().getInterfaceById(_mi->busInterface());
    const uint32_t clockHz = intf->getCanClockFrequency();
    const uint32_t bitrate = dataPhase
        ? ui->cbBitrateFD->currentData().toUInt()
        : ui->cbBitrate->currentData().toUInt();
    QSpinBox *tseg1Box = dataPhase ? ui->sbUserFdTseg1 : ui->sbUserTseg1;
    QSpinBox *tseg2Box = dataPhase ? ui->sbUserFdTseg2 : ui->sbUserTseg2;
    QSpinBox *sjwBox = dataPhase ? ui->sbUserFdSjw : ui->sbUserSjw;
    QCheckBox *customBox = dataPhase ? ui->cbUserCustomFdTiming : ui->cbUserCustomTiming;
    QLabel *samplePointLabel = dataPhase ? ui->laUserFdSamplePoint : ui->laUserSamplePoint;
    const uint32_t tseg1 = static_cast<uint32_t>(tseg1Box->value());
    const uint32_t tseg2 = static_cast<uint32_t>(tseg2Box->value());
    {
        QSignalBlocker blockSjw(sjwBox);
        sjwBox->setMaximum(static_cast<int>(tseg2));
    }
    const uint32_t sjw = static_cast<uint32_t>(sjwBox->value());
    const uint32_t samplePoint = calculateSamplePoint(tseg1, tseg2);
    uint32_t brp = 0;
    const bool validTiming = sjw <= tseg2
        && findExactPrescaler(clockHz, bitrate, tseg1, tseg2, dataPhase, brp);
    const bool customRequested = customBox->isChecked();
    const bool wasCustom = dataPhase
        ? _mi->isCustomFdBitrate()
        : _mi->isCustomBitrate();

    QString displayedSamplePoint = dataPhase
        ? CanTiming::getSamplePointFDStr(samplePoint)
        : CanTiming::getSamplePointStr(samplePoint);
    if (!validTiming) {
        displayedSamplePoint += QStringLiteral(" !");
        samplePointLabel->setToolTip(
            tr("These segments cannot generate the selected bitrate."));
    } else {
        samplePointLabel->setToolTip(QString());
    }
    samplePointLabel->setText(displayedSamplePoint);

    _enable_ui_updates = false;
    if (dataPhase) {
        if (customRequested) {
            _mi->setCustomFdBitrate((brp << 16) | (tseg1 << 8) | tseg2);
            _mi->setFdSjw(sjw);
            _mi->setFdSamplePoint(samplePoint);
            _mi->setCustomFdBitrateEn(true);
            const int samplePointIndex = ui->cbSamplePointFD->findData(samplePoint);
            if (samplePointIndex >= 0) {
                ui->cbSamplePointFD->setCurrentIndex(samplePointIndex);
            } else {
                ui->cbSamplePointFD->addItem(
                    CanTiming::getSamplePointFDStr(samplePoint), samplePoint);
                ui->cbSamplePointFD->setCurrentIndex(
                    ui->cbSamplePointFD->count() - 1);
            }
        } else {
            _mi->setCustomFdBitrateEn(false);
            if (wasCustom) {
                fillSamplePointsForFdBitrate(
                    intf, bitrate, ui->cbSamplePointFD->currentData().toUInt());
                _mi->setFdSamplePoint(ui->cbSamplePointFD->currentData().toUInt());
            }
        }
    } else {
        if (customRequested) {
            _mi->setCustomBitrate((brp << 16) | (tseg1 << 8) | tseg2);
            _mi->setSjw(sjw);
            _mi->setSamplePoint(samplePoint);
            _mi->setCustomBitrateEn(true);
            const int samplePointIndex = ui->cbSamplePoint->findData(samplePoint);
            if (samplePointIndex >= 0) {
                ui->cbSamplePoint->setCurrentIndex(samplePointIndex);
            } else {
                ui->cbSamplePoint->addItem(
                    CanTiming::getSamplePointStr(samplePoint), samplePoint);
                ui->cbSamplePoint->setCurrentIndex(ui->cbSamplePoint->count() - 1);
            }
        } else {
            _mi->setCustomBitrateEn(false);
            if (wasCustom) {
                fillSamplePointsForBitrate(
                    intf, bitrate, ui->cbSamplePoint->currentData().toUInt());
                _mi->setSamplePoint(ui->cbSamplePoint->currentData().toUInt());
            }
        }
    }
    disenableUI(_mi->doConfigure());
    _enable_ui_updates = true;
}

void GenericCanSetupPage::fillBitratesList(BusInterface *intf, unsigned selectedBitrate)
{
    QList<uint32_t> bitrates;
    for (CanTiming t : intf->getAvailableBitrates()) {
        if (!bitrates.contains(t.getBitrate())) {
            bitrates.append(t.getBitrate());
        }
    }
    std::sort(bitrates.begin(), bitrates.end());

    ui->cbBitrate->clear();
    for (uint32_t br : bitrates) {
        ui->cbBitrate->addItem(formatBitrate(br), br);
    }

    int idx = ui->cbBitrate->findData(selectedBitrate);
    if (idx < 0 && ui->cbBitrate->count() > 0) {
        idx = 0;
        for (int i = 0; i < ui->cbBitrate->count(); ++i) {
            if (ui->cbBitrate->itemData(i).toUInt() > selectedBitrate) {
                break;
            }
            idx = i;
        }
    }
    if (idx >= 0) {
        ui->cbBitrate->setCurrentIndex(idx);
    }
}

void GenericCanSetupPage::fillSamplePointsForBitrate(BusInterface *intf, unsigned selectedBitrate, unsigned selectedSamplePoint)
{
    QList<uint32_t> samplePoints;
    for (CanTiming t : intf->getAvailableBitrates()) {
        if (t.getBitrate() == selectedBitrate) {
            if (!samplePoints.contains(t.getSamplePoint())) {
                samplePoints.append(t.getSamplePoint());
            }
        }
    }
    const uint32_t capabilities = intf->getCapabilities();
    const unsigned recommendation = recommendedSamplePoint(selectedBitrate, false);
    if (selectedBitrate > 0 && (capabilities & BusInterface::capability_custom_bitrate)
        && recommendation > 0 && !samplePoints.contains(recommendation)) {
        samplePoints.append(recommendation);
    }
    if (_mi->isCustomBitrate() && !samplePoints.contains(selectedSamplePoint)) {
        samplePoints.append(selectedSamplePoint);
    }
    std::sort(samplePoints.begin(), samplePoints.end());

    ui->cbSamplePoint->clear();
    for (uint32_t sp : samplePoints) {
        ui->cbSamplePoint->addItem(CanTiming::getSamplePointStr(sp), sp);
    }
    int selectedIndex = ui->cbSamplePoint->findData(selectedSamplePoint);
    if (selectedIndex < 0 && !samplePoints.isEmpty()) {
        uint32_t closestDistance = std::numeric_limits<uint32_t>::max();
        for (int i = 0; i < samplePoints.size(); ++i) {
            const uint32_t distance = samplePoints.at(i) > selectedSamplePoint
                ? samplePoints.at(i) - selectedSamplePoint
                : selectedSamplePoint - samplePoints.at(i);
            if (distance < closestDistance) {
                closestDistance = distance;
                selectedIndex = i;
            }
        }
    }
    ui->cbSamplePoint->setCurrentIndex(selectedIndex);
}


void GenericCanSetupPage::fillFdBitrate(BusInterface *intf, unsigned selectedBitrate)
{
    QList<uint32_t> fdBitrates;
    unsigned currentArbBitrate = ui->cbBitrate->currentData().toUInt();

    for (CanTiming t : intf->getAvailableBitrates()) {
        if (t.getBitrate() == currentArbBitrate) {
            if (t.isCanFD() && !fdBitrates.contains(t.getBitrateFD())) {
                fdBitrates.append(t.getBitrateFD());
            }
        }
    }
    std::sort(fdBitrates.begin(), fdBitrates.end());

    ui->cbBitrateFD->clear();
    for (uint32_t fd_br : fdBitrates) {
        ui->cbBitrateFD->addItem(formatBitrate(fd_br), fd_br);
    }

    int idx = ui->cbBitrateFD->findData(selectedBitrate);
    if (idx >= 0) {
        ui->cbBitrateFD->setCurrentIndex(idx);
    } else if (ui->cbBitrateFD->count() > 0) {
        ui->cbBitrateFD->setCurrentIndex(0);
    }
}

void GenericCanSetupPage::fillSamplePointsForFdBitrate(BusInterface *intf, unsigned selectedBitrate, unsigned selectedSamplePoint)
{
    QList<uint32_t> samplePoints;
    for (CanTiming t : intf->getAvailableBitrates()) {
        if (t.getBitrateFD() == selectedBitrate) {
            if (!samplePoints.contains(t.getSamplePointFD())) {
                samplePoints.append(t.getSamplePointFD());
            }
        }
    }
    const uint32_t capabilities = intf->getCapabilities();
    const unsigned recommendation = recommendedSamplePoint(selectedBitrate, true);
    if (selectedBitrate > 0 && (capabilities & BusInterface::capability_custom_canfd_bitrate)
        && recommendation > 0 && !samplePoints.contains(recommendation)) {
        samplePoints.append(recommendation);
    }
    if (_mi->isCustomFdBitrate() && !samplePoints.contains(selectedSamplePoint)) {
        samplePoints.append(selectedSamplePoint);
    }
    std::sort(samplePoints.begin(), samplePoints.end());

    ui->cbSamplePointFD->clear();
    for (uint32_t sp : samplePoints) {
        ui->cbSamplePointFD->addItem(CanTiming::getSamplePointFDStr(sp), sp);
    }
    int selectedIndex = ui->cbSamplePointFD->findData(selectedSamplePoint);
    if (selectedIndex < 0 && !samplePoints.isEmpty()) {
        uint32_t closestDistance = std::numeric_limits<uint32_t>::max();
        for (int i = 0; i < samplePoints.size(); ++i) {
            const uint32_t distance = samplePoints.at(i) > selectedSamplePoint
                ? samplePoints.at(i) - selectedSamplePoint
                : selectedSamplePoint - samplePoints.at(i);
            if (distance < closestDistance) {
                closestDistance = distance;
                selectedIndex = i;
            }
        }
    }
    ui->cbSamplePointFD->setCurrentIndex(selectedIndex);
}

void GenericCanSetupPage::openBitTimingDialog(bool isDataTiming)
{
    if (!_mi) {
        return;
    }

    BusInterface *intf = backend().getInterfaceById(_mi->busInterface());
    const uint32_t clockHz = intf->getCanClockFrequency();
    const uint32_t bitrate = isDataTiming
        ? ui->cbBitrateFD->currentData().toUInt()
        : ui->cbBitrate->currentData().toUInt();
    if (clockHz == 0 || bitrate == 0) {
        QMessageBox::warning(this, tr("Bit Timing Configuration"),
            tr("The controller clock or selected bitrate is unavailable."));
        return;
    }

    const uint32_t currentTiming = isDataTiming
        ? _mi->customFdBitrate()
        : _mi->customBitrate();
    const uint32_t currentSamplePoint = isDataTiming
        ? _mi->fdSamplePoint()
        : static_cast<uint32_t>(_mi->samplePoint());
    const uint32_t currentSjw = isDataTiming ? _mi->fdSjw() : _mi->sjw();

    BitTimingDialog dialog(this, clockHz, bitrate, isDataTiming,
                           currentSamplePoint, currentSjw, currentTiming);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    BitTimingOption option{};
    uint32_t sjw = 0;
    if (!dialog.selectedTiming(option, sjw)) {
        return;
    }

    const uint32_t samplePoint = static_cast<uint32_t>(std::lround(option.samplePoint * 10.0));
    const uint32_t timingValue = (option.brp << 16) | (option.tseg1 << 8) | option.tseg2;

    _enable_ui_updates = false;
    QComboBox *samplePointBox = isDataTiming ? ui->cbSamplePointFD : ui->cbSamplePoint;
    const QString samplePointText = isDataTiming
        ? CanTiming::getSamplePointFDStr(samplePoint)
        : CanTiming::getSamplePointStr(samplePoint);
    int sampleIndex = samplePointBox->findData(samplePoint);
    if (sampleIndex < 0) {
        samplePointBox->addItem(samplePointText, samplePoint);
        sampleIndex = samplePointBox->findData(samplePoint);
    }
    samplePointBox->setCurrentIndex(sampleIndex);

    if (isDataTiming) {
        QSignalBlocker blockTseg1(ui->sbUserFdTseg1);
        QSignalBlocker blockTseg2(ui->sbUserFdTseg2);
        QSignalBlocker blockSjw(ui->sbUserFdSjw);
        ui->sbUserFdTseg1->setValue(static_cast<int>(option.tseg1));
        ui->sbUserFdTseg2->setValue(static_cast<int>(option.tseg2));
        ui->sbUserFdSjw->setMaximum(static_cast<int>(option.tseg2));
        ui->sbUserFdSjw->setValue(static_cast<int>(sjw));
        ui->cbUserCustomFdTiming->setChecked(true);
        _mi->setCustomFdBitrate(timingValue);
        _mi->setCustomFdBitrateEn(true);
        _mi->setFdSjw(sjw);
    } else {
        QSignalBlocker blockTseg1(ui->sbUserTseg1);
        QSignalBlocker blockTseg2(ui->sbUserTseg2);
        QSignalBlocker blockSjw(ui->sbUserSjw);
        ui->sbUserTseg1->setValue(static_cast<int>(option.tseg1));
        ui->sbUserTseg2->setValue(static_cast<int>(option.tseg2));
        ui->sbUserSjw->setMaximum(static_cast<int>(option.tseg2));
        ui->sbUserSjw->setValue(static_cast<int>(sjw));
        ui->cbUserCustomTiming->setChecked(true);
        _mi->setCustomBitrate(timingValue);
        _mi->setCustomBitrateEn(true);
        _mi->setSjw(sjw);
    }

    _enable_ui_updates = true;
    updateUserTiming(isDataTiming);
}

void GenericCanSetupPage::disenableUI(bool enabled)
{

    BusInterface *intf = backend().getInterfaceById(_mi->busInterface());
    uint32_t caps = intf->getCapabilities();
    const bool canFdSupported = (caps & BusInterface::capability_canfd) != 0;
    const bool showFdSettings = canFdSupported && ui->cbCanMode->currentData().toBool();
    const uint32_t clockHz = intf->getCanClockFrequency();
    const bool showNominalTimingEditor = clockHz > 0
        && ui->cbBitrate->currentData().toUInt() > 0
        && (caps & BusInterface::capability_custom_bitrate);
    const bool showFdTimingEditor = showFdSettings && clockHz > 0
        && ui->cbBitrateFD->currentData().toUInt() > 0
        && (caps & BusInterface::capability_custom_canfd_bitrate);
    const int nominalTimingOffset = showNominalTimingEditor ? 58 : 0;
    const int fdTimingOffset = showFdTimingEditor ? 58 : 0;

    ui->cbCanMode->setVisible(canFdSupported);
    ui->cbCanMode->setEnabled(canFdSupported);
    ui->line_2->setVisible(showFdSettings);
    ui->line_2->move(10, 204 + nominalTimingOffset);
    ui->label_14->setVisible(showFdSettings);
    ui->label_14->move(9, 224 + nominalTimingOffset);
    ui->label_9->setVisible(showFdSettings);
    ui->label_9->move(9, 256 + nominalTimingOffset);
    ui->cbBitrateFD->setVisible(showFdSettings);
    ui->cbBitrateFD->move(240, 256 + nominalTimingOffset);
    ui->label_10->setVisible(showFdSettings);
    ui->label_10->move(9, 288 + nominalTimingOffset);
    ui->cbSamplePointFD->setVisible(showFdSettings);
    ui->cbSamplePointFD->move(240, 288 + nominalTimingOffset);
    ui->btnDataTiming->setVisible(showFdSettings);
    ui->btnDataTiming->move(404, 286 + nominalTimingOffset);
    ui->cbUserCustomTiming->setVisible(showNominalTimingEditor);
    ui->cbUserCustomTiming->move(9, 198);
    ui->nominalUserTimingPanel->setVisible(showNominalTimingEditor);
    ui->nominalUserTimingPanel->move(140, 220);
    ui->cbUserCustomFdTiming->setVisible(showFdTimingEditor);
    ui->cbUserCustomFdTiming->move(9, 312 + nominalTimingOffset);
    ui->fdUserTimingPanel->setVisible(showFdTimingEditor);
    ui->fdUserTimingPanel->move(140, 334 + nominalTimingOffset);
    const int optionsY = showFdSettings
        ? 326 + nominalTimingOffset + fdTimingOffset
        : showNominalTimingEditor ? 268 : 230;
    ui->label_11->move(9, optionsY);
    ui->verticalLayoutWidget->move(240, optionsY);

    ui->cbBitrate->setEnabled(true);
    ui->cbSamplePoint->setEnabled(!_mi->isCustomBitrate());
    ui->btnNominalTiming->setEnabled(
        enabled && showNominalTimingEditor && !_mi->isCustomBitrate());
    ui->cbConfigOS->setEnabled(caps & BusInterface::capability_config_os);

    ui->cbBitrateFD->setEnabled(caps & BusInterface::capability_canfd);
    ui->cbSamplePointFD->setEnabled(
        !_mi->isCustomFdBitrate() && (caps & BusInterface::capability_canfd));
    ui->btnDataTiming->setEnabled(
        enabled && showFdTimingEditor && !_mi->isCustomFdBitrate());
    ui->cbUserCustomTiming->setEnabled(enabled && showNominalTimingEditor);
    const bool nominalInputsEnabled =
        enabled && showNominalTimingEditor && ui->cbUserCustomTiming->isChecked();
    ui->laUserTseg1Label->setEnabled(nominalInputsEnabled);
    ui->sbUserTseg1->setEnabled(nominalInputsEnabled);
    ui->laUserTseg2Label->setEnabled(nominalInputsEnabled);
    ui->sbUserTseg2->setEnabled(nominalInputsEnabled);
    ui->laUserSjwLabel->setEnabled(nominalInputsEnabled);
    ui->sbUserSjw->setEnabled(nominalInputsEnabled);
    ui->laUserSamplePointLabel->setEnabled(nominalInputsEnabled);
    ui->laUserSamplePoint->setEnabled(nominalInputsEnabled);
    ui->cbUserCustomFdTiming->setEnabled(enabled && showFdTimingEditor);
    const bool fdInputsEnabled =
        enabled && showFdTimingEditor && ui->cbUserCustomFdTiming->isChecked();
    ui->laUserFdTseg1Label->setEnabled(fdInputsEnabled);
    ui->sbUserFdTseg1->setEnabled(fdInputsEnabled);
    ui->laUserFdTseg2Label->setEnabled(fdInputsEnabled);
    ui->sbUserFdTseg2->setEnabled(fdInputsEnabled);
    ui->laUserFdSjwLabel->setEnabled(fdInputsEnabled);
    ui->sbUserFdSjw->setEnabled(fdInputsEnabled);
    ui->laUserFdSamplePointLabel->setEnabled(fdInputsEnabled);
    ui->laUserFdSamplePoint->setEnabled(fdInputsEnabled);
    ui->cbListenOnly->setEnabled(enabled && (caps & BusInterface::capability_listen_only));
    ui->cbOneShot->setEnabled(enabled && (caps & BusInterface::capability_one_shot));
    ui->cbTripleSampling->setEnabled(enabled && (caps & BusInterface::capability_triple_sampling));
    ui->cbAutoRestart->setEnabled(enabled && (caps & BusInterface::capability_auto_restart));

}

Backend &GenericCanSetupPage::backend()
{
    return Backend::instance();
}
