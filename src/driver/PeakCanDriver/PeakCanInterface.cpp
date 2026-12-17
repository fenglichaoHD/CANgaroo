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

#include "PeakCanInterface.h"
#include "PeakCanDriver.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

#include <QByteArray>
#include <QMutexLocker>

#include "core/Backend.h"
#include "core/BusMessage.h"
#include "core/MeasurementInterface.h"

#include <windows.h>
#include <PCANBasic.h>

namespace {

constexpr uint64_t kPcanFdClockHz = 80000000; // PCAN-USB Pro FD clock

struct PcanBitTiming
{
    unsigned brp;
    unsigned tseg1;
    unsigned tseg2;
    unsigned sjw{1};
};

static bool findPcanBitTiming(unsigned bitrate, unsigned samplePoint,
                              bool dataPhase, PcanBitTiming &timing)
{
    if (bitrate == 0) {
        return false;
    }

    const unsigned maxBrp = dataPhase ? 32 : 1024;
    const unsigned maxTseg1 = dataPhase ? 32 : 256;
    const unsigned maxTseg2 = dataPhase ? 16 : 128;
    const double targetSamplePoint = (samplePoint ? samplePoint : 875) / 1000.0;
    double bestRateError = std::numeric_limits<double>::max();
    double bestSamplePointError = std::numeric_limits<double>::max();
    bool found = false;

    for (unsigned brp = 1; brp <= maxBrp; ++brp) {
        const double idealTq = static_cast<double>(kPcanFdClockHz)
                             / (static_cast<double>(bitrate) * brp);
        const int centerTq = static_cast<int>(std::llround(idealTq));

        for (int totalTq = centerTq - 1; totalTq <= centerTq + 1; ++totalTq) {
            if (totalTq < 3 || totalTq > static_cast<int>(1 + maxTseg1 + maxTseg2)) {
                continue;
            }

            const double actualBitrate = static_cast<double>(kPcanFdClockHz)
                                       / (static_cast<double>(brp) * totalTq);
            const double rateError = std::abs(actualBitrate - bitrate) / bitrate;
            if (rateError > 0.01) {
                continue;
            }

            for (unsigned tseg2 = 1; tseg2 <= maxTseg2; ++tseg2) {
                const int tseg1 = totalTq - 1 - static_cast<int>(tseg2);
                if (tseg1 < 1 || tseg1 > static_cast<int>(maxTseg1)) {
                    continue;
                }

                const double actualSamplePoint =
                    static_cast<double>(1 + tseg1) / totalTq;
                const double samplePointError =
                    std::abs(actualSamplePoint - targetSamplePoint);
                if (samplePointError > 0.02) {
                    continue;
                }

                if (!found || rateError < bestRateError
                    || (rateError == bestRateError
                        && samplePointError < bestSamplePointError)) {
                    timing = {brp, static_cast<unsigned>(tseg1), tseg2, 1};
                    bestRateError = rateError;
                    bestSamplePointError = samplePointError;
                    found = true;
                }
            }
        }
    }

    return found;
}

static bool decodePcanCustomTiming(uint32_t encoded, unsigned sjw,
                                   bool dataPhase, PcanBitTiming &timing)
{
    const unsigned brp = (encoded >> 16) & 0xFFu;
    const unsigned tseg1 = (encoded >> 8) & 0xFFu;
    const unsigned tseg2 = encoded & 0xFFu;
    const unsigned maxBrp = dataPhase ? 32u : 255u;
    const unsigned maxTseg1 = dataPhase ? 32u : 255u;
    const unsigned maxTseg2 = dataPhase ? 16u : 128u;
    const unsigned minTseg1 = dataPhase ? 1u : 2u;
    const unsigned minTseg2 = dataPhase ? 1u : 2u;

    if (brp == 0 || brp > maxBrp || tseg1 < minTseg1 || tseg1 > maxTseg1
        || tseg2 < minTseg2 || tseg2 > maxTseg2 || sjw == 0 || sjw > tseg2) {
        return false;
    }

    timing = {brp, tseg1, tseg2, sjw};
    return true;
}

static bool buildPcanFdBitrate(unsigned nominalBitrate, unsigned nominalSamplePoint,
                               unsigned dataBitrate, unsigned dataSamplePoint,
                               const PcanBitTiming *customNominal,
                               const PcanBitTiming *customData,
                               QByteArray &bitrateString)
{
    PcanBitTiming nominal{};
    PcanBitTiming data{};
    if (customNominal) {
        nominal = *customNominal;
    } else if (!findPcanBitTiming(nominalBitrate, nominalSamplePoint, false, nominal)) {
        return false;
    }
    if (customData) {
        data = *customData;
    } else if (!findPcanBitTiming(dataBitrate, dataSamplePoint, true, data)) {
        return false;
    }

    bitrateString = QStringLiteral(
        "f_clock=80000000,nom_brp=%1,nom_tseg1=%2,nom_tseg2=%3,nom_sjw=%4,"
        "data_brp=%5,data_tseg1=%6,data_tseg2=%7,data_sjw=%8")
        .arg(nominal.brp).arg(nominal.tseg1).arg(nominal.tseg2)
        .arg(nominal.sjw).arg(data.brp).arg(data.tseg1).arg(data.tseg2).arg(data.sjw)
        .toLatin1();
    return true;
}

static bool pcanChannelSupportsFd(TPCANHandle channel)
{
    DWORD features = 0;
    return CAN_GetValue(channel, PCAN_CHANNEL_FEATURES, &features, sizeof(features))
               == PCAN_ERROR_OK
        && (features & FEATURE_FD_CAPABLE) != 0;
}

static BYTE fdLengthToDlc(unsigned length)
{
    if (length <= 8) return static_cast<BYTE>(length);
    if (length <= 12) return 9;
    if (length <= 16) return 10;
    if (length <= 20) return 11;
    if (length <= 24) return 12;
    if (length <= 32) return 13;
    if (length <= 48) return 14;
    return 15;
}

static BYTE fdDlcToLength(BYTE dlc)
{
    static const BYTE lengths[] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64
    };
    return lengths[std::min<unsigned>(dlc, 15)];
}

} // namespace

PeakCanInterface::PeakCanInterface(PeakCanDriver *driver, TPCANHandle channel, QString name)
  : BusInterface(reinterpret_cast<CanDriver*>(driver)),
    _channel(channel),
    _rxEvent(nullptr),
    _isOpen(false),
    _name(name),
    _bitrate(500000),
    _fdBitrate(2000000),
    _samplePoint(875),
    _fdSamplePoint(800),
    _isCanFD(false),
    _sjw(1),
    _fdSjw(1)
{
    memset(&_stats, 0, sizeof(_stats));
    memset(&_offset_stats, 0, sizeof(_offset_stats));
}

PeakCanInterface::~PeakCanInterface()
{
    if (_isOpen) {
        close();
    }
}

QString PeakCanInterface::getName() const
{
    return _name;
}

void PeakCanInterface::setName(QString name)
{
    _name = name;
}

QList<CanTiming> PeakCanInterface::getAvailableBitrates()
{
    QList<CanTiming> retval;
    const QList<unsigned> bitrates({5000, 10000, 20000, 33333, 47000, 50000,
                                    83333, 95000, 100000, 125000, 250000,
                                    500000, 800000, 1000000});
    const QList<unsigned> fdBitrates({500000, 1000000, 2000000, 4000000,
                                      5000000, 8000000, 10000000});
    const bool fdCapable = pcanChannelSupportsFd(_channel);
    unsigned i = 0;
    for (unsigned br : bitrates) {
        retval << CanTiming(i++, br, 0, 875);
        if (!fdCapable) {
            continue;
        }
        for (unsigned fdBr : fdBitrates) {
            if (fdBr <= br) {
                continue;
            }
            const unsigned fdSamplePoint = fdBr == 10000000 ? 875 : 800;
            PcanBitTiming nominal{};
            PcanBitTiming data{};
            if (findPcanBitTiming(br, 875, false, nominal)
                && findPcanBitTiming(fdBr, fdSamplePoint, true, data)) {
                retval << CanTiming(i++, br, fdBr, 875, fdSamplePoint);
            }
        }
    }
    return retval;
}

// Map a numeric bitrate to a PCAN baud rate constant.
static TPCANBaudrate bitrateToTPCAN(unsigned bitrate)
{
    switch (bitrate) {
        case 1000000: return PCAN_BAUD_1M;
        case  800000: return PCAN_BAUD_800K;
        case  500000: return PCAN_BAUD_500K;
        case  250000: return PCAN_BAUD_250K;
        case  125000: return PCAN_BAUD_125K;
        case  100000: return PCAN_BAUD_100K;
        case   95000: return PCAN_BAUD_95K;
        case   83333: return PCAN_BAUD_83K;
        case   50000: return PCAN_BAUD_50K;
        case   47000: return PCAN_BAUD_47K;
        case   33333: return PCAN_BAUD_33K;
        case   20000: return PCAN_BAUD_20K;
        case   10000: return PCAN_BAUD_10K;
        case    5000: return PCAN_BAUD_5K;
        default:      return PCAN_BAUD_500K;
    }
}

void PeakCanInterface::applyConfig(const MeasurementInterface &mi)
{
    if (!mi.doConfigure()) {
        log_info(QString("PeakCanInterface %1: not managed by cangaroo, skipping configuration").arg(_name));
        return;
    }
    _bitrate = mi.bitrate();
    _samplePoint = mi.samplePoint();
    _sjw = mi.sjw();
    _isCanFD = mi.isCanFD();
    _fdBitrate = mi.fdBitrate();
    _fdSamplePoint = mi.fdSamplePoint();
    _fdSjw = mi.fdSjw();
    _isCustomBitrate = mi.isCustomBitrate();
    _isCustomFdBitrate = mi.isCustomFdBitrate();
    _customBitrate = mi.customBitrate();
    _customFdBitrate = mi.customFdBitrate();
    log_info(QString("PeakCanInterface %1: configuration stored, bitrate=%2, canfd=%3, fdBitrate=%4")
                 .arg(_name).arg(_bitrate).arg(_isCanFD).arg(_fdBitrate));
}

unsigned PeakCanInterface::getBitrate()
{
    return _bitrate;
}

uint32_t PeakCanInterface::getCapabilities()
{
    uint32_t capabilities = BusInterface::capability_listen_only;
    if (pcanChannelSupportsFd(_channel)) {
        capabilities |= BusInterface::capability_canfd
                     | BusInterface::capability_custom_bitrate
                     | BusInterface::capability_custom_canfd_bitrate;
    }
    return capabilities;
}

uint32_t PeakCanInterface::getCanClockFrequency()
{
    return pcanChannelSupportsFd(_channel) ? static_cast<uint32_t>(kPcanFdClockHz) : 0u;
}

void PeakCanInterface::open()
{
    TPCANStatus status;
    const bool useFdInitialization = _isCanFD || _isCustomBitrate;
    if (useFdInitialization) {
        if (!pcanChannelSupportsFd(_channel)) {
            const QString reason = _isCanFD
                ? tr("CAN FD is configured but the channel is not FD-capable")
                : tr("Custom timing requires an FD-capable channel");
            log_error(QString("PeakCanInterface %1: %2").arg(_name, reason));
            return;
        }

        QByteArray fdBitrate;
        PcanBitTiming customNominal{};
        PcanBitTiming customData{};
        const PcanBitTiming *customNominalPtr = nullptr;
        const PcanBitTiming *customDataPtr = nullptr;
        if (_isCustomBitrate) {
            if (!decodePcanCustomTiming(_customBitrate, _sjw, false, customNominal)) {
                log_error(QString("PeakCanInterface %1: invalid custom nominal bit timing").arg(_name));
                return;
            }
            customNominalPtr = &customNominal;
        }
        if (_isCanFD && _isCustomFdBitrate) {
            if (!decodePcanCustomTiming(_customFdBitrate, _fdSjw, true, customData)) {
                log_error(QString("PeakCanInterface %1: invalid custom FD data bit timing").arg(_name));
                return;
            }
            customDataPtr = &customData;
        }
        if (!buildPcanFdBitrate(_bitrate, _samplePoint, _fdBitrate,
                                _fdSamplePoint, customNominalPtr, customDataPtr, fdBitrate)) {
            log_error(QString("PeakCanInterface %1: could not calculate CAN FD timing for %2/%3 bit/s")
                          .arg(_name).arg(_bitrate).arg(_fdBitrate));
            return;
        }
        status = CAN_InitializeFD(_channel, fdBitrate.data());
    } else {
        status = CAN_Initialize(_channel, bitrateToTPCAN(_bitrate), 0, 0, 0);
    }

    if (status != PCAN_ERROR_OK) {
        char errText[256] = {};
        CAN_GetErrorText(status, 0x09, errText); // 0x09 = English
        log_error(QString("PeakCanInterface %1: %2 failed: %3")
                      .arg(_name)
                      .arg(useFdInitialization ? QStringLiteral("CAN_InitializeFD")
                                               : QStringLiteral("CAN_Initialize"))
                      .arg(QString::fromLatin1(errText)));
        return;
    }

    // Set up a receive event so readMessage() can block with a timeout
    // instead of busy-polling.
    HANDLE hEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    status = CAN_SetValue(_channel, PCAN_RECEIVE_EVENT, &hEvent, sizeof(hEvent));
    if (status != PCAN_ERROR_OK) {
        log_error(QString("PeakCanInterface %1: PCAN_RECEIVE_EVENT setup failed")
                      .arg(_name));
        CloseHandle(hEvent);
        CAN_Uninitialize(_channel);
        return;
    }
    _rxEvent = hEvent;

    // Record the wall-clock time at channel open so that device-relative
    // PCAN timestamps (which start at 0) can be converted to Unix epoch µs.
    _channelOpenTime_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    _isOpen = true;
    log_info(QString("PeakCanInterface %1: opened").arg(_name));
}

bool PeakCanInterface::isOpen()
{
    return _isOpen;
}

void PeakCanInterface::close()
{
    if (_rxEvent) {
        CloseHandle(static_cast<HANDLE>(_rxEvent));
        _rxEvent = nullptr;
    }
    CAN_Uninitialize(_channel);
    _isOpen = false;
    log_info(QString("PeakCanInterface %1: closed").arg(_name));
}

void PeakCanInterface::sendMessage(const BusMessage &msg)
{
    if (!_isOpen) {
        log_error(QString("PeakCanInterface %1: cannot send, interface not open").arg(_name));
        return;
    }

    TPCANStatus status;
    BusMessage sentMsg = msg;
    if (_isCanFD) {
        const bool isFd = msg.isFD() || msg.getLength() > 8;
        if (isFd && msg.isRTR()) {
            log_error(QString("PeakCanInterface %1: CAN FD remote frames are not supported")
                          .arg(_name));
            _stats.tx_errors++;
            return;
        }

        TPCANMsgFD frame{};
        frame.ID = msg.getId();
        frame.MSGTYPE = msg.isExtended() ? PCAN_MESSAGE_EXTENDED : PCAN_MESSAGE_STANDARD;
        if (isFd) {
            frame.MSGTYPE = static_cast<TPCANMessageType>(frame.MSGTYPE | PCAN_MESSAGE_FD);
            if (msg.isBRS()) {
                frame.MSGTYPE = static_cast<TPCANMessageType>(frame.MSGTYPE | PCAN_MESSAGE_BRS);
            }
            if (msg.isESI()) {
                frame.MSGTYPE = static_cast<TPCANMessageType>(frame.MSGTYPE | PCAN_MESSAGE_ESI);
            }
        }
        if (msg.isRTR()) {
            frame.MSGTYPE = static_cast<TPCANMessageType>(frame.MSGTYPE | PCAN_MESSAGE_RTR);
        }

        const unsigned payloadLength = std::min<unsigned>(msg.getLength(), 64);
        frame.DLC = isFd ? fdLengthToDlc(payloadLength)
                         : static_cast<BYTE>(std::min<unsigned>(payloadLength, 8));
        const unsigned sentLength = isFd ? fdDlcToLength(frame.DLC) : frame.DLC;
        if (!msg.isRTR()) {
            for (unsigned i = 0; i < payloadLength; ++i) {
                frame.DATA[i] = msg.getByte(static_cast<uint8_t>(i));
            }
        }

        sentMsg.setLength(static_cast<uint8_t>(sentLength));
        sentMsg.setFD(isFd);
        sentMsg.setBRS(isFd && msg.isBRS());
        sentMsg.setESI(isFd && msg.isESI());
        for (unsigned i = payloadLength; i < sentLength; ++i) {
            sentMsg.setByte(static_cast<uint8_t>(i), 0);
        }

        status = CAN_WriteFD(_channel, &frame);
    } else {
        if (msg.isFD()) {
            log_error(QString("PeakCanInterface %1: CAN FD frame requested while the channel is configured for classic CAN")
                          .arg(_name));
            _stats.tx_errors++;
            return;
        }

        TPCANMsg frame{};
        frame.ID = msg.getId();
        frame.MSGTYPE = msg.isExtended() ? PCAN_MESSAGE_EXTENDED : PCAN_MESSAGE_STANDARD;
        if (msg.isRTR()) {
            frame.MSGTYPE = static_cast<TPCANMessageType>(frame.MSGTYPE | PCAN_MESSAGE_RTR);
        }
        frame.LEN = (msg.getLength() > 8) ? 8 : static_cast<BYTE>(msg.getLength());
        if (!msg.isRTR()) {
            for (int i = 0; i < frame.LEN; i++) {
                frame.DATA[i] = msg.getByte(i);
            }
        }
        status = CAN_Write(_channel, &frame);
    }

    if (status != PCAN_ERROR_OK) {
        char errText[256] = {};
        CAN_GetErrorText(status, 0x09, errText);
        const char *writeFunction = _isCanFD ? "CAN_WriteFD" : "CAN_Write";
        log_error(QString("PeakCanInterface %1: %2 failed: %3")
                      .arg(_name, QString::fromLatin1(writeFunction), errText));
        _stats.tx_errors++;
    } else {
        _stats.tx_count++;
        addFrameBits(sentMsg);

        BusMessage txMsg = sentMsg;
        txMsg.setRX(false);
        auto now = std::chrono::system_clock::now().time_since_epoch();
        txMsg.setTimestamp_us(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
        QMutexLocker lock(&_txMutex);
        _txMsgList.append(txMsg);
    }
}

bool PeakCanInterface::readMessage(QList<BusMessage> &msglist, unsigned int timeout_ms)
{
    if (!_isOpen) {
        return false;
    }

    // Enqueue tx messages
    {
        QMutexLocker lock(&_txMutex);
        msglist.append(_txMsgList);
        _txMsgList.clear();
    }

    bool hasTx = !msglist.isEmpty();
    if (hasTx)
    {
        timeout_ms = 1;
    }

    DWORD waitResult = WaitForSingleObject(static_cast<HANDLE>(_rxEvent), timeout_ms);
    if (waitResult != WAIT_OBJECT_0) {
        return hasTx;
    }

    bool received = false;
    for (;;) {
        uint32_t id;
        TPCANMessageType messageType;
        BYTE length;
        const BYTE *data;
        uint64_t deviceTimestampUs;
        TPCANMsg classicFrame{};
        TPCANTimestamp classicTimestamp{};
        TPCANMsgFD fdFrame{};
        TPCANTimestampFD fdTimestamp = 0;

        TPCANStatus status;
        if (_isCanFD) {
            status = CAN_ReadFD(_channel, &fdFrame, &fdTimestamp);
            id = fdFrame.ID;
            messageType = fdFrame.MSGTYPE;
            const bool isFd = (messageType & PCAN_MESSAGE_FD) != 0;
            length = isFd ? fdDlcToLength(fdFrame.DLC)
                          : static_cast<BYTE>(std::min<unsigned>(fdFrame.DLC, 8));
            data = fdFrame.DATA;
            deviceTimestampUs = fdTimestamp;
        } else {
            status = CAN_Read(_channel, &classicFrame, &classicTimestamp);
            id = classicFrame.ID;
            messageType = classicFrame.MSGTYPE;
            length = std::min<BYTE>(classicFrame.LEN, 8);
            data = classicFrame.DATA;
            deviceTimestampUs =
                (static_cast<uint64_t>(classicTimestamp.millis_overflow) * 0x100000000ULL
                 + classicTimestamp.millis) * 1000ULL + classicTimestamp.micros;
        }

        if (status != PCAN_ERROR_OK) {
            if (status & (PCAN_ERROR_OVERRUN | PCAN_ERROR_QOVERRUN)) {
                _stats.rx_overruns++;
            }
            if (!(status & PCAN_ERROR_QRCVEMPTY)) {
                _stats.rx_errors++;
            }
            break;
        }

        if (messageType & PCAN_MESSAGE_STATUS) {
            // Bus status frame — update error counter, don't forward to trace
            _stats.rx_errors++;
            continue;
        }

        BusMessage msg;
        msg.setId(id);
        msg.setExtended((messageType & PCAN_MESSAGE_EXTENDED) != 0);
        msg.setRTR((messageType & PCAN_MESSAGE_RTR) != 0);
        const bool isFd = (messageType & PCAN_MESSAGE_FD) != 0;
        msg.setFD(isFd);
        msg.setBRS(isFd && (messageType & PCAN_MESSAGE_BRS) != 0);
        msg.setESI(isFd && (messageType & PCAN_MESSAGE_ESI) != 0);
        msg.setInterfaceId(getId());

        // PCAN timestamp is relative to channel open (starts at 0).
        // Add the wall-clock baseline captured at open() to produce Unix-epoch µs.
        const uint64_t total_us = _channelOpenTime_us + deviceTimestampUs;
        msg.setTimestamp(total_us / 1000000ULL, total_us % 1000000ULL);

        msg.setLength(length);
        for (int i = 0; i < length; i++) {
            msg.setByte(i, data[i]);
        }

        msglist.append(msg);
        _stats.rx_count++;
        addFrameBits(msg);
        received = true;
    }

    return hasTx || received;
}

bool PeakCanInterface::updateStatistics()
{
    return _isOpen;
}

void PeakCanInterface::resetStatistics()
{
    _offset_stats = _stats;
    BusInterface::resetStatistics();
}

uint32_t PeakCanInterface::getState()
{
    if (!_isOpen) {
        return state_stopped;
    }

    TPCANStatus status = CAN_GetStatus(_channel);

    if (status & PCAN_ERROR_BUSOFF)    return state_bus_off;
    if (status & PCAN_ERROR_BUSHEAVY)  return state_passive;
    if (status & PCAN_ERROR_BUSLIGHT)  return state_warning;

    return state_ok;
}

int PeakCanInterface::getNumRxFrames()  { return (int)(_stats.rx_count    - _offset_stats.rx_count);    }
int PeakCanInterface::getNumRxErrors()  { return       _stats.rx_errors   - _offset_stats.rx_errors;    }
int PeakCanInterface::getNumRxOverruns(){ return (int)(_stats.rx_overruns - _offset_stats.rx_overruns); }
int PeakCanInterface::getNumTxFrames()  { return (int)(_stats.tx_count    - _offset_stats.tx_count);    }
int PeakCanInterface::getNumTxErrors()  { return       _stats.tx_errors   - _offset_stats.tx_errors;    }
int PeakCanInterface::getNumTxDropped() { return (int)(_stats.tx_dropped  - _offset_stats.tx_dropped);  }

TPCANHandle PeakCanInterface::getChannel() const
{
    return _channel;
}
