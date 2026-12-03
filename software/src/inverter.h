#ifndef INVERTER_H
#define INVERTER_H

#include <QList>
#include "defines.h"
#include "ve_service.h"

class PowerInfo;
class BasicPowerInfo;
class VeQItem;

class Inverter : public VeService
{
	Q_OBJECT
public:
	Inverter(VeQItem *root, const DeviceInfo &deviceInfo, int deviceInstance, QObject *parent = 0);

	/*!
	 * Error code as returned by the fronius inverter
	 */
	int errorCode() const;

	void setErrorCode(int code);

	/*!
	 * Status as returned by the fronius inverter
	 * - 0-6: Startup
	 * - 7: Running
	 * - 8: Standby
	 * - 9: Boot loading
	 * - 10: Error
	 */
	int statusCode() const;

	void setStatusCode(int code);

	void invalidateStatusCode();

	QString productName() const;

	QString customName() const;

	void setCustomName(const QString &name);

	void setLimiterModel(quint16 model);

	QString hostName() const;

	int modbusPort() const;

	int networkId() const;

	void setHostName(const QString &h);

	int port() const;

	void setPort(int p);

	InverterPosition position() const;

	void setPosition(InverterPosition p);

	const DeviceInfo &deviceInfo() const
	{
		return mDeviceInfo;
	}

	BasicPowerInfo *meanPowerInfo();

	PowerInfo *l1PowerInfo();

	PowerInfo *l2PowerInfo();

	PowerInfo *l3PowerInfo();

	PowerInfo *getPowerInfo(InverterPhase phase);

	void setMaxPower(double p);

	double powerLimit() const;

	void setPowerLimit(double p);

	/*!
	 * Sets whether the production part of the PowerGuard API is available.
	 * When it becomes available, Active is set to 0 and the limits to -1
	 * (not set). When not available, all paths are invalid.
	 */
	void setPowerGuardSupported(bool supported);

	/// True if /PowerGuard/Production/Active is set to 1.
	bool powerGuardActive() const;

	/// The PowerGuard production power limit in W, or NaN if not set (-1).
	double powerGuardPower() const;

	/// The PowerGuard production current limit for a phase in A, or NaN if not set (-1).
	double powerGuardCurrent(InverterPhase phase) const;

	int handleSetValue(VeQItem *item, const QVariant &variant) override;

	/// Returns a string describing the location ('<serial>@<ip-address>:<port>').
	QString location() const;

	void setTrackerVoltage(int t, double v);

	void setTrackerPower(int t, double p);

signals:
	void customNameChanged();

	void positionChanged();

	void hostNameChanged();

	void portChanged();

	void powerLimitRequested(double value);

	void powerGuardChanged();

private:
	void updateConnectionItem();

	DeviceInfo mDeviceInfo;
	VeQItem *mErrorCode;
	VeQItem *mStatusCode;
	VeQItem *mMaxPower;
	VeQItem *mPowerLimit;
	VeQItem *mPosition;
	VeQItem *mDeviceInstance;
	VeQItem *mCustomName;
	VeQItem *mLimiterModel;
	VeQItem *mProductName;
	VeQItem *mConnection;
	VeQItem *mPowerGuardActive;
	VeQItem *mPowerGuardPower;
	VeQItem *mPowerGuardCurrent[3];

	BasicPowerInfo *mMeanPowerInfo;
	PowerInfo *mL1PowerInfo;
	PowerInfo *mL2PowerInfo;
	PowerInfo *mL3PowerInfo;

	// Tracker voltage/power
	QList<VeQItem *> mTrackerVoltage;
	QList<VeQItem *> mTrackerPower;
};

#endif // INVERTER_H
