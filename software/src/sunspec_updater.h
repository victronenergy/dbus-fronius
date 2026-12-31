#ifndef INVERTER_MODBUS_UPDATER_H
#define INVERTER_MODBUS_UPDATER_H

#include <QObject>
#include <QList>
#include <QAbstractSocket>
#include <QString>
#include <memory>
#include "powerguard.hpp"

class DataProcessor;
class Inverter;
class InverterSettings;
class ModbusReply;
class ModbusTcpClient;
class QTimer;
class BaseLimiter;
class Settings;

class SunspecUpdater: public QObject
{
	Q_OBJECT
public:
	explicit SunspecUpdater(BaseLimiter *limiter, Inverter *inverter, InverterSettings *settings, Settings *globalSettings, QObject *parent = 0);

	virtual ~SunspecUpdater();

	static bool hasConnectionTo(QString host, int port, int id);

	static bool hasConnectionTo(QString host);

signals:
	void connectionLost();

	void inverterModelChanged();

private slots:
	void onReadCompleted();

	void onWriteCompleted();

	void onPowerLimitRequested(double value);

	void onConnected();

	void onLimiterDetected(bool success);

	void onLimiterInitialised(bool success);

	void onEnableLimiterChanged();

	void onDisconnected();

	void onTimer();

	void onPowerLimitExpired();

	void onPowerLimitRefresh();

	void onPhaseChanged();

	void onPowerLimitTimeoutChanged();

protected:
	virtual void readPowerAndVoltage();

	virtual bool parsePowerAndVoltage(QVector<quint16> values);

	virtual void readPhaseData();

	virtual void parsePhaseData(QVector<quint16> values);

	Inverter *inverter() { return mInverter; }

	InverterSettings *settings() { return mSettings; }

	DataProcessor *processor() { return mDataProcessor; }

	void readHoldingRegisters(quint16 startRegister, quint16 count);

	void setInverterState(int sunSpecState);

private:
	enum ModbusState {
		ReadPowerAndVoltage,
		ReadPhaseData, // Model 701 only, see readPhaseData
		ReadTrackerData,
		WritePowerLimit,
		ResetPowerLimit,
		DetectLimiter,
		Idle
	};

	enum OperatingState {
		SunspecOff = 1,
		SunspecSleeping = 2,
		SunspecStarting = 3,
		SunspecMppt = 4,
		SunspecThrottled = 5,
		SunspecShutdown = 6,
		SunspecFault = 7,
		SunspecStandby = 8
	};

	bool writePowerLimit(double powerLimitPct);

	bool resetPowerLimit();

	bool onPowerGuardChange(const PowerGuard::Limits &proposed);

	void setPowerGuardSupported(bool supported);

	double powerGuardLimitPct();

	double effectivePowerLimitPct();

	void applyPowerLimit();

	void requestPowerLimitWrite();

	void clearPowerLimit();

	void connectModbusClient();

	void startNextAction(ModbusState state);

	ModbusState nextStateAfterRead();

	bool startActionIfIdle(ModbusState state);

	void startIdleTimer();

	bool handleModbusError(ModbusReply *reply);

	bool takePendingReply(ModbusReply *reply);

	void handleError();

	void logInverterInfo();

	void logSmaTrackers(const QVector<quint16> &values);

	Inverter *mInverter;
	InverterSettings *mSettings;
	Settings *mGlobalSettings;
	ModbusTcpClient *mModbusClient;
	QTimer *mTimer;
	QTimer *mPowerLimitTimer; // Expiry of the limit requested on /Ac/PowerLimit
	QTimer *mPowerLimitRefreshTimer; // Rewrites the limit before the inverter reverts it
	DataProcessor *mDataProcessor;
	ModbusState mCurrentState;
	// The request the state machine is waiting for, see takePendingReply
	ModbusReply *mPendingReply;
	double mPowerLimitPct; // The limit written to the inverter
	double mAcPowerLimitPct; // The limit requested on /Ac/PowerLimit, NaN if none
	std::unique_ptr<PowerGuard> mPowerGuard; // The /PowerGuard/Production/... paths
	PowerGuard::Limits mPowerGuardLimits; // The production limits accepted on D-Bus
	double mPowerGuardVoltage; // Last known average voltage, for current limits
	bool mLimiting; // True if a limit was written and not reset since
	int mRetryCount;
	bool mWritePowerLimitRequested;
	bool mResetPowerLimitRequested;
	static QList<SunspecUpdater*> mUpdaters; // to keep track of inverters we have a connection with
	BaseLimiter *mLimiter;
	QTimer *mLimiterRedetectTimer;
	bool mLimiterRedetectRequested;
	bool mLimiterDetected;
	bool mTrackerInfoLogged; // The SMA tracker layout is logged once per connection
};

class FroniusSunspecUpdater : public SunspecUpdater
{
	Q_OBJECT
public:
	explicit FroniusSunspecUpdater(BaseLimiter *limiter, Inverter *inverter, InverterSettings *settings, Settings *globalSettings, QObject *parent = 0);
private:
	bool parsePowerAndVoltage(QVector<quint16> values) override;
};

class Sunspec2018Updater : public SunspecUpdater
{
	Q_OBJECT
public:
	explicit Sunspec2018Updater(BaseLimiter *limiter, Inverter *inverter, InverterSettings *settings, Settings *globalSettings, QObject *parent = 0);
private:
	void readPowerAndVoltage() override;

	bool parsePowerAndVoltage(QVector<quint16> values) override;

	void readPhaseData() override;

	void parsePhaseData(QVector<quint16> values) override;
};

// Limiting functionality

class BaseLimiter : public QObject
{
	Q_OBJECT
public:
	explicit BaseLimiter(Inverter *parent);

	virtual void onConnected(ModbusTcpClient *client);

	virtual void initialize();

	virtual ModbusReply *writePowerLimit(double powerLimitPct) = 0;

	virtual ModbusReply *resetPowerLimit() = 0;

	/*!
	 * Sets the timeout, in seconds, written to the inverter, after which it
	 * reverts to its previous power limit if no new instruction is received.
	 */
	void setPowerLimitTimeout(int seconds) { mPowerLimitTimeout = seconds; }

signals:
	void detected(bool);

	void initialised(bool);

protected:
	Inverter *mInverter;
	ModbusTcpClient *mClient;
	int mPowerLimitTimeout = 120;
};

class SunspecLimiter : public BaseLimiter
{
	Q_OBJECT
public:
	explicit SunspecLimiter(Inverter *parent);

	void onConnected(ModbusTcpClient *client) override;

	void initialize() override;

	ModbusReply *writePowerLimit(double powerLimitPct) override;

	ModbusReply *resetPowerLimit() override;
};

class Sunspec2018Limiter : public BaseLimiter
{
	Q_OBJECT
public:
	explicit Sunspec2018Limiter(Inverter *parent);

	void onConnected(ModbusTcpClient *client) override;

	void initialize() override;

	ModbusReply *writePowerLimit(double powerLimitPct) override;

	ModbusReply *resetPowerLimit() override;
};

#endif // INVERTER_MODBUS_UPDATER_H
