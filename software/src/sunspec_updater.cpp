#include <qnumeric.h>
#include <QTimer>
#include <QStringList>
#include "products.h"
#include "froniussolar_api.h"
#include "data_processor.h"
#include "inverter.h"
#include "sunspec_updater.h"
#include "inverter_settings.h"
#include "modbus_tcp_client.h"
#include "modbus_reply.h"
#include "power_info.h"
#include "sunspec_tools.h"
#include "settings.h"

QList<SunspecUpdater*> SunspecUpdater::mUpdaters;

static const int LimiterRedetectInterval = 5 * 60 * 1000; // ms

SunspecUpdater::SunspecUpdater(BaseLimiter *limiter, Inverter *inverter, InverterSettings *settings, Settings *globalSettings, QObject *parent):
	QObject(parent),
	mInverter(inverter),
	mSettings(settings),
	mGlobalSettings(globalSettings),
	mModbusClient(new ModbusTcpClient(this)),
	mTimer(new QTimer(this)),
	mPowerLimitTimer(new QTimer(this)),
	mPowerLimitRefreshTimer(new QTimer(this)),
	mDataProcessor(new DataProcessor(inverter, settings, this)),
	mCurrentState(Idle),
	mPendingReply(nullptr),
	mPowerLimitPct(1.0),
	mAcPowerLimitPct(qQNaN()),
	mPowerGuard(new PowerGuard(inverter->root())),
	mPowerGuardVoltage(230.0),
	mLimiting(false),
	mRetryCount(0),
	mWritePowerLimitRequested(false),
	mResetPowerLimitRequested(false),
	mLimiter(limiter),
	mLimiterRedetectTimer(new QTimer(this)),
	mLimiterRedetectRequested(false),
	mLimiterDetected(false),
	mTrackerInfoLogged(false)
{
	Q_ASSERT(inverter != 0);
	connectModbusClient();
	mModbusClient->setTimeout(5000);
	mModbusClient->connectToServer(inverter->hostName(), inverter->modbusPort());
	connect(
		mInverter, SIGNAL(powerLimitRequested(double)),
		this, SLOT(onPowerLimitRequested(double)));
	mTimer->setSingleShot(true);
	connect(mTimer, SIGNAL(timeout()), this, SLOT(onTimer()));
	mPowerLimitTimer->setSingleShot(true);
	connect(mPowerLimitTimer, SIGNAL(timeout()), this, SLOT(onPowerLimitExpired()));
	mPowerLimitRefreshTimer->setSingleShot(true);
	connect(mPowerLimitRefreshTimer, SIGNAL(timeout()), this, SLOT(onPowerLimitRefresh()));
	// Periodically redo limiter detection until it succeeds. Support may only
	// become available some time after startup (SMA), or detection may fail due
	// to a transient error (SolarEdge). Once detected, support is assumed to
	// stay, so that an error cannot switch it off.
	mLimiterRedetectTimer->setInterval(LimiterRedetectInterval);
	connect(mLimiterRedetectTimer, &QTimer::timeout, this, [this]() {
		if (!mLimiterDetected)
			mLimiterRedetectRequested = true;
	});
	connect(mSettings, SIGNAL(phaseChanged()), this, SLOT(onPhaseChanged()));
	connect(mGlobalSettings, SIGNAL(powerLimitTimeoutChanged()),
		this, SLOT(onPowerLimitTimeoutChanged()));

	// Apply the configured power-limit timeout to the limiter and the
	// programmatic reset timer (which fires 10 seconds earlier).
	onPowerLimitTimeoutChanged();

	mUpdaters.append(this);
	logInverterInfo();
}

SunspecUpdater::~SunspecUpdater()
{
	// If the updater is being deleted, the connection is lost. Remove the
	// updater from static member mUpdaters.
	mUpdaters.removeAll(this);
}

// Model 160 (multiple MPPT) is a 10 register fixed block followed by a 20
// register repeating block per tracker. The scale factors sit in the fixed
// block and are not static, Fronius inverters change them at runtime, so they
// have to be read together with the tracker data rather than cached at
// detection time.
//
// The window therefore starts at DCV_SF (offset 3) instead of at the first
// repeating block (offset 10). To stay within one modbus request it stops at
// the DCW of the last tracker, dropping the unused tail of that block (DCWH,
// Tms, Tmp, DCSt, DCEvt). That is 20 * n - 1 registers, 119 for the maximum of
// 6 trackers.
//
// SMA also publishes the tracker current: DCA at offset 9 of each tracker block,
// scaled by DCA_SF at offset 2. For SMA the window therefore starts at DCA_SF
// and covers all 20 * n registers, 120 for 6 trackers. DCSt is not implemented
// by SMA and is not published, it is only reported in the diagnostics where it
// happens to fall inside the window. An SMA with a single tracker is handled
// like the other manufacturers.
//
// Offsets used below are relative to the start of the window. For the other
// manufacturers DCV_SF and DCW_SF are 0 and 1, and tracker i has DCV at
// 20 * i + 17 and DCW at 20 * i + 18. For SMA DCA_SF, DCV_SF and DCW_SF are 0,
// 1 and 2, and tracker i has DCA, DCV and DCW at 20 * i + 17, 18 and 19.
//
// The readers below take model offsets (relative to the model ID register) and
// convert them with trackerIndex: the scale factors are at 2, 3 and 4 (DCA_SF,
// DCV_SF, DCW_SF), tracker i's block starts at 10 + 20 * i, and in it DCA, DCV,
// DCW are at 9, 10, 11 and DCSt at 17.
static const quint16 TrackerReadOffset = 3;
static const quint16 SmaTrackerReadOffset = 2;

static bool readsTrackerCurrent(const DeviceInfo &deviceInfo)
{
	return deviceInfo.productId == VE_PROD_ID_PV_INVERTER_SMA && deviceInfo.numberOfTrackers > 1;
}

// Model offset of the first register of the tracker read window
static quint16 trackerReadOffset(const DeviceInfo &deviceInfo)
{
	return readsTrackerCurrent(deviceInfo) ? SmaTrackerReadOffset : TrackerReadOffset;
}

static quint16 trackerReadCount(const DeviceInfo &deviceInfo)
{
	int count = 20 * deviceInfo.numberOfTrackers;
	if (!readsTrackerCurrent(deviceInfo))
		--count; // Without DCA the window ends at the DCW of the last tracker
	return static_cast<quint16>(count);
}

// Index in the tracker read window of the register at a model offset
static int trackerIndex(const DeviceInfo &deviceInfo, int modelOffset)
{
	return modelOffset - trackerReadOffset(deviceInfo);
}

// The register at modelOffset, scaled by the scale factor at scaleOffset.
// getScaledValue yields NaN for a 0xFFFF value or a 0x8000 scale factor, both
// meaning "not implemented" in SunSpec.
static double trackerValue(const QVector<quint16> &values, const DeviceInfo &deviceInfo,
	int modelOffset, int scaleOffset)
{
	return getScaledValue(values, trackerIndex(deviceInfo, modelOffset), 1,
		trackerIndex(deviceInfo, scaleOffset), false);
}

static QString trackerText(double value)
{
	return qIsFinite(value) ? QString::number(value) : QString("n/a");
}

// Logs what was recognised. Deliberately without serial number or address.
void SunspecUpdater::logInverterInfo()
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	if (deviceInfo.productId != VE_PROD_ID_PV_INVERTER_SMA)
		return;
	QStringList models;
	for (quint16 model: deviceInfo.sunspecModels)
		models.append(QString::number(model));
	qInfo().noquote() << "Recognised" << deviceInfo.productName
		<< "firmware" << deviceInfo.firmwareVersion;
	qInfo().noquote() << "SunSpec models:" << models.join(",");
}

// Diagnostics for the SMA trackers. The layout is logged once per connection,
// together with the first readings. Later readings are only logged in debug
// mode, so that eg night-time readings do not fill the log.
void SunspecUpdater::logSmaTrackers(const QVector<quint16> &values)
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	const int modelBase = deviceInfo.trackerModelOffset; // Absolute register of the model
	const bool firstRead = !mTrackerInfoLogged;
	mTrackerInfoLogged = true;
	if (firstRead) {
		qInfo().noquote() << QString("SMA model 160 at register %1: %2 trackers, read %3 registers from %4")
			.arg(modelBase).arg(deviceInfo.numberOfTrackers)
			.arg(trackerReadCount(deviceInfo)).arg(modelBase + trackerReadOffset(deviceInfo));
		qInfo().noquote() << QString("SMA scale factors, multiplier (n/a = not implemented): DCA %1, DCV %2, DCW %3")
			.arg(trackerText(getScale(values, trackerIndex(deviceInfo, 2))))
			.arg(trackerText(getScale(values, trackerIndex(deviceInfo, 3))))
			.arg(trackerText(getScale(values, trackerIndex(deviceInfo, 4))));
	}
	for (int i=0; i < deviceInfo.numberOfTrackers; ++i) {
		const int block = 10 + 20 * i; // Model offset of the tracker block
		if (firstRead) {
			QString dcSt = QString("DCSt %1 not read").arg(modelBase + block + 17);
			if (trackerIndex(deviceInfo, block + 17) < values.size()) {
				const quint16 raw = values[trackerIndex(deviceInfo, block + 17)];
				dcSt = QString("DCSt %1 = %2").arg(modelBase + block + 17)
					.arg(raw == 0xFFFF ? QString("0xFFFF (not implemented, not published)") : QString::number(raw));
			}
			qInfo().noquote() << QString("SMA tracker %1 registers %2-%3: DCA %4, DCV %5, DCW %6, %7")
				.arg(i).arg(modelBase + block).arg(modelBase + block + 19)
				.arg(modelBase + block + 9).arg(modelBase + block + 10).arg(modelBase + block + 11)
				.arg(dcSt);
		}
		const QString readings = QString("SMA tracker %1: I=%2 A, V=%3 V, P=%4 W").arg(i)
			.arg(trackerText(trackerValue(values, deviceInfo, block + 9, 2)))
			.arg(trackerText(trackerValue(values, deviceInfo, block + 10, 3)))
			.arg(trackerText(trackerValue(values, deviceInfo, block + 11, 4)));
		if (firstRead)
			qInfo().noquote() << readings;
		else
			qDebug().noquote() << readings;
	}
}

void SunspecUpdater::startNextAction(ModbusState state)
{
	mCurrentState = state;
	mPendingReply = nullptr;
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	switch (mCurrentState) {
	case ReadPowerAndVoltage:
		readPowerAndVoltage();
		break;
	case ReadPhaseData:
		readPhaseData();
		break;
	case ReadTrackerData:
		readHoldingRegisters(deviceInfo.trackerModelOffset + trackerReadOffset(deviceInfo),
			trackerReadCount(deviceInfo));
		break;
	case WritePowerLimit:
	{
		if (writePowerLimit(mPowerLimitPct)) {
			mInverter->setPowerLimit(mPowerLimitPct * deviceInfo.maxPower);
			mPowerLimitRefreshTimer->start();
		} else {
			startNextAction(ReadPowerAndVoltage);
		}
		break;
	}
	case ResetPowerLimit:
		if (!resetPowerLimit())
			startNextAction(ReadPowerAndVoltage);
		break;
	case DetectLimiter:
		mLimiter->onConnected(mModbusClient);
		break;
	case Idle:
		startIdleTimer();
		break;
	default:
		Q_ASSERT(false);
		break;
	}
}

// After reading all data, write or reset the power limit if requested, or
// else go idle.
SunspecUpdater::ModbusState SunspecUpdater::nextStateAfterRead()
{
	// The limit derived from PowerGuard current limits depends on the
	// measured voltage. Rewrite it if it drifted away from what was written.
	if (mLimiting && !mWritePowerLimitRequested) {
		double pct = effectivePowerLimitPct();
		if (qIsFinite(pct) && qAbs(pct - mPowerLimitPct) > 0.01) {
			mPowerLimitPct = pct;
			mWritePowerLimitRequested = true;
		}
	}
	ModbusState state = Idle;
	if (mResetPowerLimitRequested)
		state = ResetPowerLimit;
	else if (mWritePowerLimitRequested)
		state = WritePowerLimit;
	mResetPowerLimitRequested = false;
	mWritePowerLimitRequested = false;
	return state;
}

// Every request must go through the state machine, which has at most one
// request in flight. When it is waiting for its timer, no request is in
// flight, so it can be cut short: start the given action right away when idle,
// or retry the current one after an error, in which case the action is taken
// up by nextStateAfterRead. Returns true if the action was started.
bool SunspecUpdater::startActionIfIdle(ModbusState state)
{
	if (!mTimer->isActive() || !mModbusClient->isConnected())
		return false;
	mTimer->stop();
	if (mCurrentState == Idle) {
		startNextAction(state);
		return true;
	}
	startNextAction(mCurrentState);
	return false;
}

void SunspecUpdater::startIdleTimer()
{
	mTimer->setInterval(mCurrentState == Idle ? 1000 : 5000);
	mTimer->start();
}

void SunspecUpdater::setInverterState(int sunSpecState)
{
	int froniusState = 0;
	switch (sunSpecState) {
	case SunspecOff:
		froniusState = 0;
		break;
	case SunspecSleeping:
	case SunspecShutdown:
	case SunspecStandby:
		froniusState = 8;
		break;
	case SunspecStarting:
		froniusState = 3;
		break;
	case SunspecMppt:
		froniusState = 11;
		break;
	case SunspecThrottled:
		froniusState = 12;
		break;
	case SunspecFault:
		froniusState = 10;
		break;
	default:
		mInverter->invalidateStatusCode();
		froniusState = 99;
	}
	mInverter->setStatusCode(froniusState);
}

void SunspecUpdater::readHoldingRegisters(quint16 startRegister, quint16 count)
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	ModbusReply *reply = mModbusClient->readHoldingRegisters(deviceInfo.networkId, startRegister, count);
	mPendingReply = reply;
	connect(reply, SIGNAL(finished()), this, SLOT(onReadCompleted()));
}

// The state machine interprets a reply according to mCurrentState, and every
// completed request starts the next one, so there must never be more than one
// request in flight. Should a reply arrive that is not the one we are waiting
// for, drop it, so that a second chain of requests dies out instead of having
// its replies parsed as something else.
bool SunspecUpdater::takePendingReply(ModbusReply *reply)
{
	if (reply != mPendingReply) {
		qWarning() << "Dropping unexpected modbus reply from" << mInverter->location()
			<< "in state" << mCurrentState;
		return false;
	}
	mPendingReply = nullptr;
	return true;
}

bool SunspecUpdater::handleModbusError(ModbusReply *reply)
{
	if (reply->error() == ModbusReply::NoException) {
		mRetryCount = 0;
		return true;
	}
	handleError();
	return false;
}

void SunspecUpdater::handleError()
{
	++mRetryCount;
	if (mRetryCount > 5) {
		mRetryCount = 0;

		// Let the others know the connection could not be recovered.
		emit connectionLost();
	}
	startIdleTimer();
}

void SunspecUpdater::onReadCompleted()
{
	ModbusReply *reply = static_cast<ModbusReply *>(sender());
	reply->deleteLater();
	if (!takePendingReply(reply))
		return;
	// Once per error streak, the retries would otherwise fill the log
	if (mCurrentState == ReadTrackerData && reply->error() != ModbusReply::NoException &&
			mRetryCount == 0 && readsTrackerCurrent(mInverter->deviceInfo())) {
		const DeviceInfo &deviceInfo = mInverter->deviceInfo();
		qWarning() << "SMA tracker read failed, modbus error" << reply->error() << "for"
			<< trackerReadCount(deviceInfo) << "registers from"
			<< deviceInfo.trackerModelOffset + trackerReadOffset(deviceInfo);
	}
	if (!handleModbusError(reply))
		return;

	QVector<quint16> values = reply->registers();

	mRetryCount = 0;

	ModbusState nextState = mCurrentState;
	switch (mCurrentState) {
	case ReadPowerAndVoltage:
	{
		if (values.isEmpty())
			break;

		if (!parsePowerAndVoltage(values)) {
			nextState = Idle;
			break;
		}

		const DeviceInfo &deviceInfo = mInverter->deviceInfo();

		// Model 701 is too large to read in a single request, so the
		// per-phase measurements are fetched separately. A single phase
		// inverter has none we publish, so don't bother in that case.
		if (deviceInfo.inverterModel == 701 && deviceInfo.phaseCount > 1) {
			nextState = ReadPhaseData;
			break;
		}

		// If we have tracker data, read it
		if (deviceInfo.numberOfTrackers > 0) {
			nextState = ReadTrackerData;
			break;
		}

		nextState = nextStateAfterRead();
		break;
	}
	case ReadPhaseData:
	{
		if (values.isEmpty())
			break;

		parsePhaseData(values);

		// If we have tracker data, read it
		if (mInverter->deviceInfo().numberOfTrackers > 0) {
			nextState = ReadTrackerData;
			break;
		}

		nextState = nextStateAfterRead();
		break;
	}
	case ReadTrackerData:
	{
		const DeviceInfo &deviceInfo = mInverter->deviceInfo();
		if (values.size() == trackerReadCount(deviceInfo)) {
			for (int i=0; i < deviceInfo.numberOfTrackers; ++i) {
				// Model offsets within tracker i's block, see above
				const int block = 10 + 20 * i;
				if (readsTrackerCurrent(deviceInfo))
					mInverter->setTrackerCurrent(i, trackerValue(values, deviceInfo, block + 9, 2));
				mInverter->setTrackerVoltage(i, trackerValue(values, deviceInfo, block + 10, 3));
				mInverter->setTrackerPower(i, trackerValue(values, deviceInfo, block + 11, 4));
			}
			if (readsTrackerCurrent(deviceInfo))
				logSmaTrackers(values);
		}
		nextState = nextStateAfterRead();
		break;
	}
	default:
		Q_ASSERT(false);
		nextState = ReadPowerAndVoltage;
		break;
	}
	startNextAction(nextState);
}

void SunspecUpdater::onWriteCompleted()
{
	ModbusReply *reply = static_cast<ModbusReply *>(sender());
	reply->deleteLater();
	if (!takePendingReply(reply))
		return;
	startNextAction(ReadPowerAndVoltage);
}

void SunspecUpdater::onPowerLimitRequested(double value)
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	// An invalid power limit means that power limiting is not supported. So we ignore the request.
	if (!qIsFinite(mInverter->powerLimit()))
		return;
	mAcPowerLimitPct = qBound(0.0, value / deviceInfo.maxPower, 1.0);
	mPowerLimitTimer->start();
	applyPowerLimit();
}

// A PowerGuard limit must be -1 (not set) or non-negative.
static bool isValidPowerGuardLimit(double limit)
{
	return qIsFinite(limit) && (limit >= 0 || limit == PowerGuard::LIMIT_UNSET);
}

// Called when PowerGuard writes one of the production paths, with the limits
// as they will be after the write.
bool SunspecUpdater::onPowerGuardChange(const PowerGuard::Limits &proposed)
{
	if (!isValidPowerGuardLimit(proposed.power))
		return false;
	for (double current: proposed.current) {
		if (!isValidPowerGuardLimit(current))
			return false;
	}
	mPowerGuardLimits = proposed;
	applyPowerLimit();
	return true;
}

// Publishes the production part of the PowerGuard API while power limiting is
// available, and removes it otherwise. Limits already set are kept when it is
// published again, eg when the limiter is initialised again after a
// reconnect.
void SunspecUpdater::setPowerGuardSupported(bool supported)
{
	PowerGuard::Config config;
	if (supported) {
		config.production.phaseCount = 3;
		config.production.onChange = [this](PowerGuard::Direction, PowerGuard::Field,
				const PowerGuard::Limits &proposed) {
			return onPowerGuardChange(proposed);
		};
	} else {
		mPowerGuardLimits = PowerGuard::Limits();
	}
	mPowerGuard->configure(config);
}

// Returns NaN for a PowerGuard limit that is not set (-1).
static double powerGuardLimit(double value)
{
	return value >= 0 ? value : qQNaN();
}

double SunspecUpdater::powerGuardLimitPct()
{
	if (!mPowerGuardLimits.active)
		return qQNaN();

	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	if (!(deviceInfo.maxPower > 0))
		return qQNaN();

	double limit = powerGuardLimit(mPowerGuardLimits.power);

	// The phases this inverter feeds into.
	QList<InverterPhase> phases;
	if (deviceInfo.phaseCount > 1) {
		for (int i=0; i<deviceInfo.phaseCount && i<3; ++i)
			phases.append(static_cast<InverterPhase>(PhaseL1 + i));
	} else if (mSettings->phase() == MultiPhase) {
		// Single phase inverter in a split-phase system
		phases << PhaseL1 << PhaseL2;
	} else {
		phases << mSettings->phase();
	}

	// A PV-inverter feeds all its phases equally, so the lowest current limit
	// applies to all of them.
	double current = qQNaN();
	double voltage = 0;
	int voltageCount = 0;
	foreach (InverterPhase phase, phases) {
		double c = powerGuardLimit(mPowerGuardLimits.current[phase - PhaseL1]);
		if (qIsFinite(c) && !(c >= current))
			current = c;
		double v = mInverter->getPowerInfo(phase)->voltage();
		if (qIsFinite(v) && v > 0) {
			voltage += v;
			++voltageCount;
		}
	}

	if (qIsFinite(current)) {
		// Without a measured voltage (eg at night), use the last known one.
		if (voltageCount > 0)
			mPowerGuardVoltage = voltage / voltageCount;
		double p = current * mPowerGuardVoltage * phases.size();
		if (!(p >= limit))
			limit = p;
	}

	if (!qIsFinite(limit))
		return qQNaN();
	return qBound(0.0, limit / deviceInfo.maxPower, 1.0);
}

double SunspecUpdater::effectivePowerLimitPct()
{
	double pct = powerGuardLimitPct();
	if (qIsFinite(mAcPowerLimitPct) && !(pct <= mAcPowerLimitPct))
		pct = mAcPowerLimitPct;
	return pct;
}

void SunspecUpdater::applyPowerLimit()
{
	// An invalid power limit means that power limiting is not supported.
	if (!qIsFinite(mInverter->powerLimit()))
		return;

	double pct = effectivePowerLimitPct();
	if (!qIsFinite(pct)) {
		if (mLimiting) {
			// Cancel limiter by resetting WMaxLim_Ena to zero.  Depending
			// on the PV-inverter and its configuration, this will either
			// cause it to go to full power, or to go to zero.
			mLimiting = false;
			mWritePowerLimitRequested = false;
			mPowerLimitRefreshTimer->stop();
			if (!startActionIfIdle(ResetPowerLimit))
				mResetPowerLimitRequested = true;
			mInverter->setPowerLimit(mInverter->deviceInfo().maxPower);
		}
		return;
	}

	mLimiting = true;
	mPowerLimitPct = pct;
	requestPowerLimitWrite();
}

void SunspecUpdater::requestPowerLimitWrite()
{
	// A new limit supersedes a pending reset
	mResetPowerLimitRequested = false;
	if (!startActionIfIdle(WritePowerLimit))
		mWritePowerLimitRequested = true;
}

void SunspecUpdater::onConnected()
{
	if (mLimiter) {
		// Make sure no signals survive from last time
		disconnect(mLimiter, SIGNAL(detected(bool)), 0, 0);
		disconnect(mLimiter, SIGNAL(initialised(bool)), 0, 0);
		connect(mLimiter, SIGNAL(detected(bool)), this, SLOT(onLimiterDetected(bool)));
		connect(mLimiter, SIGNAL(initialised(bool)), this, SLOT(onLimiterInitialised(bool)));
		// A new connection always does a full detection
		mLimiterDetected = false;
		mLimiterRedetectRequested = false;
		mLimiterRedetectTimer->start();
		startNextAction(DetectLimiter);
	} else {
		startNextAction(ReadPowerAndVoltage);
	}
}

void SunspecUpdater::onLimiterDetected(bool success)
{
	mLimiterDetected = success;
	// This also answers any request made while detection was running
	mLimiterRedetectRequested = false;

	if (success) {
		const DeviceInfo &deviceInfo = mInverter->deviceInfo();
		if (deviceInfo.deviceType != 0 || // fronius
			deviceInfo.productId == VE_PROD_ID_PV_INVERTER_ABB) {
			mSettings->setLimiterSupported(LimiterForcedEnabled);
			mLimiter->initialize();
		} else {
			mSettings->setLimiterSupported(LimiterEnabled);
			disconnect(mSettings, SIGNAL(enableLimiterChanged()), 0, 0);
			connect(mSettings, SIGNAL(enableLimiterChanged()), this, SLOT(onEnableLimiterChanged()));
			if (mSettings->enableLimiter()) {
				mLimiter->initialize();
			} else {
				clearPowerLimit();
				mInverter->setPowerLimit(qQNaN());
				setPowerGuardSupported(false);
				startNextAction(ReadPowerAndVoltage);
			}
		}
	} else {
		mSettings->setLimiterSupported(LimiterDisabled);
		clearPowerLimit();
		mInverter->setPowerLimit(qQNaN());
		setPowerGuardSupported(false);
		startNextAction(ReadPowerAndVoltage);
	}
}

void SunspecUpdater::onLimiterInitialised(bool success)
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	if (success) {
		qInfo() << "Power limiting available on" << mInverter->location();
		// The limiter was just (re)initialised, the inverter is not
		// limited. Reapply any limit that is still in force.
		mLimiting = false;
		mInverter->setPowerLimit(deviceInfo.maxPower);
		setPowerGuardSupported(true);
		applyPowerLimit();
	} else {
		mLimiterDetected = false; // Try again at the next redetection
		clearPowerLimit();
		mInverter->setPowerLimit(qQNaN());
		setPowerGuardSupported(false);
	}

	startNextAction(ReadPowerAndVoltage);
}

void SunspecUpdater::onEnableLimiterChanged()
{
	if (mSettings->enableLimiter()) {
		// Initialising the limiter sends requests, so leave that to the state
		// machine. Redetection initialises it once it succeeds.
		if (mLimiter)
			mLimiterRedetectRequested = true;
	} else {
		mWritePowerLimitRequested = false;
		if (!startActionIfIdle(ResetPowerLimit))
			mResetPowerLimitRequested = true;
		mInverter->setPowerLimit(qQNaN());
		setPowerGuardSupported(false);
		clearPowerLimit(); // Cancel any pending timeouts
	}
}

void SunspecUpdater::onDisconnected()
{
	mCurrentState = ReadPowerAndVoltage;
	handleError();
}

void SunspecUpdater::onTimer()
{
	Q_ASSERT(!mTimer->isActive());
	if (!mModbusClient->isConnected()) {
		mModbusClient->connectToServer(mInverter->hostName(), mInverter->modbusPort());
	} else if (mCurrentState == Idle && mLimiterRedetectRequested) {
		mLimiterRedetectRequested = false;
		startNextAction(DetectLimiter);
	} else {
		startNextAction(mCurrentState == Idle ? ReadPowerAndVoltage : mCurrentState);
	}
}

void SunspecUpdater::onPowerLimitExpired()
{
	// The limit on /Ac/PowerLimit expired. A PowerGuard limit, if any,
	// remains in force.
	mAcPowerLimitPct = qQNaN();
	applyPowerLimit();
}

void SunspecUpdater::onPowerLimitRefresh()
{
	// Rewrite the limit before the inverter-side timeout reverts it. A
	// PowerGuard limit does not expire.
	if (mLimiting)
		applyPowerLimit();
}

void SunspecUpdater::clearPowerLimit()
{
	mLimiting = false;
	mWritePowerLimitRequested = false;
	mAcPowerLimitPct = qQNaN();
	mPowerLimitTimer->stop();
	mPowerLimitRefreshTimer->stop();
}

void SunspecUpdater::onPowerLimitTimeoutChanged()
{
	int timeout = mGlobalSettings->powerLimitTimeout();
	if (mLimiter)
		mLimiter->setPowerLimitTimeout(timeout);
	// The programmatic reset fires halfway before the inverter-side timeout,
	// so the inverter-side timeout only acts as a backup.
	mPowerLimitTimer->setInterval((timeout/2) * 1000);
	mPowerLimitRefreshTimer->setInterval((timeout/2) * 1000);
}

void SunspecUpdater::onPhaseChanged()
{
	if (mInverter->deviceInfo().phaseCount > 1)
		return;
	mInverter->l1PowerInfo()->resetValues();
	mInverter->l2PowerInfo()->resetValues();
	mInverter->l3PowerInfo()->resetValues();
}

void SunspecUpdater::connectModbusClient()
{
	connect(mModbusClient, SIGNAL(connected()), this, SLOT(onConnected()));
	connect(mModbusClient, SIGNAL(disconnected()), this, SLOT(onDisconnected()));
}


bool SunspecUpdater::hasConnectionTo(QString host, int port, int id)
{
	foreach (SunspecUpdater *u, mUpdaters) {
		if ((host == u->mInverter->hostName())
			&& (id == u->mInverter->networkId())
			&& (port == u->mInverter->modbusPort())) {
			return true;
		}
	}
	return false;
}

bool SunspecUpdater::hasConnectionTo(QString host)
{
	foreach (SunspecUpdater *u, mUpdaters) {
		if (host == u->mInverter->hostName())
			return true;
	}
	return false;
}

void SunspecUpdater::readPowerAndVoltage()
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	if (deviceInfo.retrievalMode == ProtocolSunSpecFloat)
		readHoldingRegisters(deviceInfo.inverterModelOffset, 62);
	else
		readHoldingRegisters(deviceInfo.inverterModelOffset, 52);
}

bool SunspecUpdater::writePowerLimit(double powerLimitPct)
{
	if (!mLimiter)
		return false;
	ModbusReply *reply = mLimiter->writePowerLimit(powerLimitPct);
	mPendingReply = reply;
	connect(reply, SIGNAL(finished()), this, SLOT(onWriteCompleted()));
	return true;
}

bool SunspecUpdater::resetPowerLimit()
{
	if (!mLimiter)
		return false;

	ModbusReply *reply = mLimiter->resetPowerLimit();
	if (reply == 0)
		return false;

	mPendingReply = reply;
	connect(reply, SIGNAL(finished()), this, SLOT(onWriteCompleted()));
	return true;
}

bool SunspecUpdater::parsePowerAndVoltage(QVector<quint16> values)
{
	int modelId = values[0];
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	ProtocolType retrievalMode = modelId > 103 ? ProtocolSunSpecFloat : ProtocolSunSpecIntSf;
	int phaseCount = modelId % 10;
	if (retrievalMode != deviceInfo.retrievalMode || phaseCount != deviceInfo.phaseCount) {
		emit inverterModelChanged();
		return false; // go to idle
	}
	if (deviceInfo.retrievalMode == ProtocolSunSpecFloat) {
		if (values.size() != 62)
			return false;
		double power = getFloat(values, 22);
		if (qIsFinite(power)) {
			CommonInverterData cid;
			cid.acCurrent = getFloat(values, 2);
			cid.acPower = power;
			// sunspec does not provide a voltage for the system as a whole. This does not
			// make a lot of sense. Since previous versions of dbus-fronius published this
			// value (retrieved via the Solar API) we use the value from phase 1.
			cid.acVoltage = getFloat(values, 16);
			cid.totalEnergy = getFloat(values, 32);
			mDataProcessor->process(cid);

			if (deviceInfo.phaseCount > 1) {
				ThreePhasesInverterData tpid;
				tpid.acCurrentPhase1 = getFloat(values, 4);
				tpid.acCurrentPhase2 = getFloat(values, 6);
				tpid.acCurrentPhase3 = getFloat(values, 8);
				tpid.acVoltagePhase1 = getFloat(values, 16);
				tpid.acVoltagePhase2 = getFloat(values, 18);
				tpid.acVoltagePhase3 = getFloat(values, 20);
				mDataProcessor->process(tpid);
			} else if (mSettings->phase() == MultiPhase) {
				// A single phase inverter used as a Multiphase
				// generator. This only makes sense in a split-phase
				// system. Typical in North America, and fully
				// supported by Fronius.
				mDataProcessor->processSplitPhase(cid);
			}
		}
		setInverterState(values[48]);
	} else {
		if (values.size() != 52)
			return false;
		// In older versions of the Fronius firmware, power value and its scaling were sometimes
		// 0 even when it was obvious that the value should have been different. It seemed to
		// be indicating some kind of error situation.
		double power = getScaledValue(values, 14, 1, 15, true);
		if (qIsFinite(power)) {
			CommonInverterData cid;
			cid.acCurrent = getScaledValue(values, 2, 1, 6, false);
			cid.acPower = power;
			// sunspec does not provide a voltage for the system as a whole. This does not
			// make a lot of sense. Since previous versions of dbus-fronius published this
			// value (retrieved via the Solar API) we use the value from phase 1.
			cid.acVoltage = getScaledValue(values, 10, 1, 13, false);
			cid.totalEnergy = getScaledValue(values, 24, 2, 26, false);
			mDataProcessor->process(cid);

			if (deviceInfo.phaseCount > 1) {
				ThreePhasesInverterData tpid;
				tpid.acCurrentPhase1 = getScaledValue(values, 3, 1, 6, false);
				tpid.acCurrentPhase2 = getScaledValue(values, 4, 1, 6, false);
				tpid.acCurrentPhase3 = getScaledValue(values, 5, 1, 6, false);
				tpid.acVoltagePhase1 = getScaledValue(values, 10, 1, 13, false);
				tpid.acVoltagePhase2 = getScaledValue(values, 11, 1, 13, false);
				tpid.acVoltagePhase3 = getScaledValue(values, 12, 1, 13, false);
				mDataProcessor->process(tpid);
			} else if (mSettings->phase() == MultiPhase) {
				// A single phase inverter used as a Multiphase
				// generator. This only makes sense in a split-phase
				// system. Typical in North America, and fully
				// supported by Fronius.
				mDataProcessor->processSplitPhase(cid);
			}
		}
		setInverterState(values[38]);
	}
	return true;
}

// Only model 701 is too large to read in a single request, so only
// Sunspec2018Updater splits off a second read for the per-phase measurements.
// The state machine does not enter ReadPhaseData for the other models, but go
// idle rather than stall if it somehow does.
void SunspecUpdater::readPhaseData()
{
	Q_ASSERT(false);
	startNextAction(Idle);
}

void SunspecUpdater::parsePhaseData(QVector<quint16> values)
{
	Q_UNUSED(values);
	Q_ASSERT(false);
}

// Extended classes relating to Fronius specific updating
// ======================================================
// Fronius inverters send a null payload during certain solar net timeouts. We
// want to filter for those.
static const QVector<quint16> FroniusNullFrame = {
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

FroniusSunspecUpdater::FroniusSunspecUpdater(BaseLimiter *limiter, Inverter *inverter, InverterSettings *settings, Settings *globalSettings, QObject *parent):
	SunspecUpdater(limiter, inverter, settings, globalSettings, parent)
{
}

bool FroniusSunspecUpdater::parsePowerAndVoltage(QVector<quint16> values)
{
	// Filter data for Fronius inverters that send a frame consisting of all
	// zeros, with Status=7. By returning true, the register will be fetched
	// again immediately.
	if (inverter()->deviceInfo().retrievalMode == ProtocolSunSpecIntSf &&
			values.mid(2, 36) == FroniusNullFrame) {
		qDebug() << "Fronius Null-frame detected" << values;
		return true;
	}

	return SunspecUpdater::parsePowerAndVoltage(values);
}


// Extended classes for 700-series models, for Sunspec > 2018
// ==========================================================

// Model 701 is 153 registers long, too long for a single modbus request, and
// some inverters cap requests well below the modbus maximum. A Growatt was
// observed to reject anything over 118 registers, a Solis over 85. So it is
// read in two parts, each skipping whatever we don't use at the end.
//
// The first part holds the totals, from InvSt (offset 4) up to and including
// the TotWhInj energy counter (offsets 19 to 22), so 19 registers. The second
// holds the per-phase measurements, from the current of phase 1 (offset 45) up
// to the voltage of phase 3 (offset 93), so 49 registers. The second read is
// only done for a multi-phase inverter.
//
// The scale factors (offsets 113 to 122) fall outside both windows, but they
// never change, so they are read once during detection and kept in DeviceInfo.
//
// Offsets used when parsing below are relative to the start of the window they
// belong to, that is, the offset within the model minus the read offset.
static const quint16 Sunspec2018ReadOffset = 4;
static const quint16 Sunspec2018ReadCount = 19;
static const quint16 Sunspec2018PhaseOffset = 45;
static const quint16 Sunspec2018PhaseCount = 49;

Sunspec2018Updater::Sunspec2018Updater(BaseLimiter *limiter, Inverter *inverter, InverterSettings *settings, Settings *globalSettings, QObject *parent):
	SunspecUpdater(limiter, inverter, settings, globalSettings, parent)
{
}

void Sunspec2018Updater::readPowerAndVoltage()
{
	readHoldingRegisters(
		inverter()->deviceInfo().inverterModelOffset + Sunspec2018ReadOffset,
		Sunspec2018ReadCount);
}

bool Sunspec2018Updater::parsePowerAndVoltage(QVector<quint16> values)
{
	if (values.size() != Sunspec2018ReadCount)
		return false;

	const DeviceInfo &deviceInfo = inverter()->deviceInfo();

	CommonInverterData cid;
	cid.acPower = getValueWithScale(values, 6, 1, deviceInfo.acPowerScale, true);
	cid.acCurrent = getValueWithScale(values, 10, 1, deviceInfo.acCurrentScale, true);
	cid.acVoltage = getValueWithScale(values, 12, 1, deviceInfo.acVoltageScale, false);

	cid.totalEnergy = getValueWithScale(values, 15, 4, deviceInfo.totalEnergyScale, false);
	processor()->process(cid);

	if (deviceInfo.phaseCount <= 1 && settings()->phase() == MultiPhase) {
		// A single phase inverter across phases, in North America.
		processor()->processSplitPhase(cid);
	}

	// +1 because 2018 enum is literally off by one from the earlier spec
	setInverterState(values[0] + 1);
	return true;
}

void Sunspec2018Updater::readPhaseData()
{
	readHoldingRegisters(
		inverter()->deviceInfo().inverterModelOffset + Sunspec2018PhaseOffset,
		Sunspec2018PhaseCount);
}

void Sunspec2018Updater::parsePhaseData(QVector<quint16> values)
{
	if (values.size() != Sunspec2018PhaseCount)
		return;

	const DeviceInfo &deviceInfo = inverter()->deviceInfo();

	// The three phases are 23 registers apart.
	ThreePhasesInverterData tpid;
	tpid.acCurrentPhase1 = getValueWithScale(values, 0, 1, deviceInfo.acCurrentScale, true);
	tpid.acCurrentPhase2 = getValueWithScale(values, 23, 1, deviceInfo.acCurrentScale, true);
	tpid.acCurrentPhase3 = getValueWithScale(values, 46, 1, deviceInfo.acCurrentScale, true);

	tpid.acVoltagePhase1 = getValueWithScale(values, 2, 1, deviceInfo.acVoltageScale, false);
	tpid.acVoltagePhase2 = getValueWithScale(values, 25, 1, deviceInfo.acVoltageScale, false);
	tpid.acVoltagePhase3 = getValueWithScale(values, 48, 1, deviceInfo.acVoltageScale, false);
	processor()->process(tpid);
}

BaseLimiter::BaseLimiter(Inverter *parent) :
	QObject(parent),
	mInverter(parent)
{
}

void BaseLimiter::onConnected(ModbusTcpClient *client)
{
	mClient = client;
}

void BaseLimiter::initialize()
{
	emit initialised(true);
}

// Limiter for model 123 (basic sunspec limiter)
SunspecLimiter::SunspecLimiter(Inverter *parent) :
	BaseLimiter(parent)
{
}

void SunspecLimiter::onConnected(ModbusTcpClient *client)
{
	BaseLimiter::onConnected(client);

	// If model 123 exists, this will be non-zero.
	emit detected(
		mInverter->deviceInfo().powerLimitScale > 0 &&
		mInverter->deviceInfo().maxPower > 0);
}

void SunspecLimiter::initialize()
{
	emit initialised(true);
}

ModbusReply *SunspecLimiter::writePowerLimit(double powerLimitPct)
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();

	QVector<quint16> values;
	quint16 pct = static_cast<quint16>(qRound(powerLimitPct * deviceInfo.powerLimitScale));
	values.append(pct);
	values.append(0); // unused
	values.append(mPowerLimitTimeout);
	values.append(0); // unused
	values.append(1); // enabled power throttle mode
	return mClient->writeMultipleHoldingRegisters(deviceInfo.networkId, deviceInfo.immediateControlOffset + 5, values);
}

ModbusReply *SunspecLimiter::resetPowerLimit()
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	return mClient->writeMultipleHoldingRegisters(deviceInfo.networkId, deviceInfo.immediateControlOffset + 9, QVector<quint16>() << 0);
}

// Limiter for model 704 (2018 sunspec limiter)
Sunspec2018Limiter::Sunspec2018Limiter(Inverter *parent) :
	BaseLimiter(parent)
{
}

void Sunspec2018Limiter::onConnected(ModbusTcpClient *client)
{
	BaseLimiter::onConnected(client);

	// If model 704 exists, this will be non-zero.
	emit detected(
		mInverter->deviceInfo().powerLimitScale > 0 &&
		mInverter->deviceInfo().maxPower > 0);
}

void Sunspec2018Limiter::initialize()
{
	emit initialised(true);
}

ModbusReply *Sunspec2018Limiter::writePowerLimit(double powerLimitPct)
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();

	QVector<quint16> values;
	quint16 pct = static_cast<quint16>(qRound(powerLimitPct * deviceInfo.powerLimitScale));
	values.append(1); // WMaxLimPctEna
	values.append(pct); // WMaxLimPct
	values.append(0); // WMaxLimPctRvrt, revert to 0%
	values.append(1); // WMaxLimPctEnaRvrt, enable reverting to 0%
	values.append(mPowerLimitTimeout); // WMaxLimPctRvrtTms
	return mClient->writeMultipleHoldingRegisters(deviceInfo.networkId, deviceInfo.immediateControlOffset + 14, values);
}

ModbusReply *Sunspec2018Limiter::resetPowerLimit()
{
	const DeviceInfo &deviceInfo = mInverter->deviceInfo();
	return mClient->writeMultipleHoldingRegisters(deviceInfo.networkId, deviceInfo.immediateControlOffset + 14, QVector<quint16>() << 0);
}
