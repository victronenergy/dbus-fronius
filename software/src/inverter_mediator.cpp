#include <QRegularExpression>
#include "products.h"
#include "defines.h"
#include "inverter.h"
#include "fronius_inverter.h"
#include "gateway_interface.h"
#include "inverter_mediator.h"
#include "sunspec_updater.h"
#include "solaredge_limiter.h"
#include "sma_limiter.h"
#include "inverter_settings.h"
#include "solar_api_updater.h"
#include "settings.h"
#include "ve_qitem_init_monitor.h"

InverterMediator::InverterMediator(const DeviceInfo &device, GatewayInterface *gateway,
								   Settings *settings, QObject *parent):
	QObject(parent),
	mDeviceInfo(device),
	mInverter(0),
	mGateway(gateway),
	mSettings(settings),
	mSettingsReady(false)
{
	QString settingsPath = QString("Inverters/%1").arg(
		Settings::createInverterId(device.uniqueId));
	VeQItem *settingsRoot = settings->root()->itemGetOrCreate(settingsPath, false);
	mInverterSettings = new InverterSettings(settingsRoot, this);
	VeQItemInitMonitor::monitor(mInverterSettings->root(), this, SLOT(onSettingsInitialized()));
}

bool InverterMediator::processNewInverter(const DeviceInfo &deviceInfo)
{
	if (mDeviceInfo.uniqueId != deviceInfo.uniqueId) {
		if (mInverter != 0 &&
			mInverter->hostName() == deviceInfo.hostName &&
			mInverter->deviceInfo().modbusPort == deviceInfo.modbusPort &&
			mInverter->deviceInfo().networkId == deviceInfo.networkId) {
			qInfo() << "Another inverter found @"
						<< deviceInfo.hostName
						<< ':' << deviceInfo.networkId
						<< "closing down" << deviceInfo.uniqueId;
			// So we found an inverter whose communication settings matches ours.
			// We can only assume this inverter is no longer available there, so
			// we give up and hope it will return somewhere else.
			mInverter->deleteLater();
			mInverter = 0;
		}
		return false;
	}

	// Don't allow retrievalMode to go backwards to solarapi. In the unlikely event that
	// the user really did disable modbus-tcp on the inverter, rather let it time out
	// and do a rescan. This prevents switching back to a less capable protocol
	// repeatedly because of a slow network or datamanager.
	if (mInverter != 0 && mDeviceInfo.retrievalMode != deviceInfo.retrievalMode &&
			deviceInfo.retrievalMode != ProtocolFroniusSolarApi) {
		qInfo() << "Inverter retrieval mode has changed @" << mInverter->location();
		mInverter->deleteLater();
		mInverter = 0;
	}

	// A PV-inverter may answer on more than one address, for example when
	// it is connected by both ethernet and Wi-Fi. Stay with the address we
	// are connected to. If that connection is lost, a later scan will find
	// it on the other one.
	if (mInverter != 0 && mInverter->hostName() != deviceInfo.hostName) {
		qDebug() << "Connected to" << mInverter->location()
			<< ", ignoring the same inverter at" << deviceInfo.hostName;
		return true;
	}

	mDeviceInfo = deviceInfo;
	updateStoredAddress();
	if (mInverter != 0) {
		if (mInverter->port() != deviceInfo.port) {
			mInverter->setPort(deviceInfo.port);
			qInfo() << "Updated connection settings:" << mInverter->location();
		}
		return true;
	}
	if (!mInverterSettings->isActive())
		return true;
	mInverter = createInverter();
	if (mInverter) {
		qInfo() << "Inverter reactivated:" << mInverter->location();
		startAcquisition();
		onSettingsCustomNameChanged();
		onSettingsPositionChanged();
	}
	return true;
}

void InverterMediator::onSettingsInitialized()
{
	// Connect the signals now that the settings are up
	connect(mInverterSettings, SIGNAL(isActiveChanged()), this, SLOT(onIsActivatedChanged()));
	connect(mInverterSettings, SIGNAL(positionChanged()), this, SLOT(onSettingsPositionChanged()));
	connect(mInverterSettings, SIGNAL(customNameChanged()), this, SLOT(onSettingsCustomNameChanged()));

	mSettingsReady = true;
	updateStoredAddress();

	if (!mInverterSettings->isActive()) {
		if (mInverter) {
			mInverter->deleteLater();
			mInverter = 0;
		}
		return;
	}

	/* Migration, if this is a multi-phase inverter, make sure localsettings
	 * reflect it. */
	if (mDeviceInfo.phaseCount > 1 && mInverterSettings->phase() != MultiPhase) {
		mInverterSettings->setPhase(MultiPhase);
	}

	/* Persist the phase count and serial number to settings so the GUI has
	 * access to it. */
	mInverterSettings->setPhaseCount(mDeviceInfo.phaseCount);
	mInverterSettings->setSerialNumber(
		mDeviceInfo.serialNumber.isEmpty() ? mDeviceInfo.uniqueId : mDeviceInfo.serialNumber);

	Q_ASSERT(mInverter == 0);
	mInverter = createInverter();
	if (mInverter) {
		qInfo() << "New inverter:" << mInverter->location();
		startAcquisition();
		onSettingsCustomNameChanged();
		onSettingsPositionChanged();
	}
}

void InverterMediator::onIsActivatedChanged()
{
	if (mInverterSettings->isActive()) {
		mGateway->startDetection();
	} else {
		if (mInverter == 0)
			return;
		qInfo() << "Inverter deactivated:" << mInverter->location();
		mInverter->deleteLater();
		mInverter = 0;
	}
}

void InverterMediator::onConnectionLost()
{
	qWarning() << "Lost connection with: " << mInverter->location();
	// Start device scan, maybe the IP address of the data card has changed.
	mGateway->startDetection();
	// Do not delete the inverter here because right now a function within The updater is emitting
	// the isConnectedChanged signal. Deleting the inverter will also delete the updater while a
	// function in the class is still on the stack.
	mInverter->deleteLater();
	mInverter = 0;
}

void InverterMediator::onInverterModelChanged()
{
	qWarning() << "Config change in: " << mInverter->location();
	// Start device scan, which will force a config reread.
	mGateway->startDetection();
	// Do not delete the inverter here because right now a function within The updater is emitting
	// the isConnectedChanged signal. Deleting the inverter will also delete the updater while a
	// function in the class is still on the stack.
	mInverter->deleteLater();
	mInverter = 0;
}

void InverterMediator::updateStoredAddress()
{
	if (!mSettingsReady)
		return;

	QString oldHost = mInverterSettings->ipAddress();
	if (oldHost == mDeviceInfo.hostName)
		return;

	mInverterSettings->setIpAddress(mDeviceInfo.hostName);
	if (oldHost.isEmpty())
		return;

	qInfo() << "PV inverter moved from" << oldHost << "to" << mDeviceInfo.hostName;
	mMovedFrom = oldHost;
}

QString InverterMediator::takeMovedFrom()
{
	QString r = mMovedFrom;
	mMovedFrom.clear();
	return r;
}

void InverterMediator::onSettingsPositionChanged()
{
	if (mInverter == 0)
		return;
	mInverter->setPosition(mInverterSettings->position());
}

void InverterMediator::onSettingsCustomNameChanged()
{
	if (mInverter == 0)
		return;
	mInverter->setCustomName(mInverterSettings->customName());
}

void InverterMediator::onInverterCustomNameChanged()
{
	if (mInverter == 0)
		return;
	mInverterSettings->setCustomName(mInverter->customName());
}

void InverterMediator::onInverterPositionChanged()
{
	if (mInverter == 0)
		return;
	mInverterSettings->setPosition(mInverter->position());
}

void InverterMediator::startAcquisition()
{
	Q_ASSERT(mInverter != 0);
	mInverter->setPosition(mInverterSettings->position());
	if (mDeviceInfo.retrievalMode == ProtocolFroniusSolarApi) {
		SolarApiUpdater *updater = new SolarApiUpdater(mInverter, mInverterSettings, mInverter);
		connect(updater, SIGNAL(connectionLost()), this, SLOT(onConnectionLost()));
	} else {
		// Select the right limiter
		BaseLimiter *limiter = 0;
		if (mDeviceInfo.productId == VE_PROD_ID_PV_INVERTER_SOLAREDGE) {
			qInfo() << "Using non-sunspec SolarEdge limiter";
			limiter = new SolarEdgeLimiter(mInverter);
		} else if (mDeviceInfo.productId == VE_PROD_ID_PV_INVERTER_SMA) {
			switch (mDeviceInfo.immediateControlModel) {
			case 123:
				qInfo() << "Using SMA profile 1.1 limiter";
				limiter = new SmaLimiter(mInverter);
				break;
			case 704:
				qInfo() << "Using SMA profile 2.0 limiter";
				limiter = new Sma2018Limiter(mInverter);
				break;
			}
			mInverter->setLimiterModel(mDeviceInfo.immediateControlModel);
		} else {
			switch (mDeviceInfo.immediateControlModel) {
			case 123:
				qInfo() << "Using legacy sunspec limiter";
				limiter = new SunspecLimiter(mInverter);
				break;
			case 704:
				qInfo() << "Using IEEE1547-2018 limiter";
				limiter = new Sunspec2018Limiter(mInverter);
				break;
			}
			mInverter->setLimiterModel(mDeviceInfo.immediateControlModel);
		}

		// If no limiter object was created, detection didn't find model 123/704
		// this time. onLimiterDetected() is the only other place that updates
		// LimiterSupported, and it's only reachable via limiter->onConnected(),
		// so without this it stays stuck at whatever a previous detection set
		// it to (e.g. a device that used to support limiting and no longer does).
		if (limiter == 0) {
			mInverterSettings->setLimiterSupported(LimiterDisabled);
		}

		if (mDeviceInfo.retrievalMode == ProtocolSunSpec2018) {
			qInfo() << "Using protocol IEEE1547-2018";
			Sunspec2018Updater *updater = new Sunspec2018Updater(
				limiter, mInverter, mInverterSettings, mSettings, mInverter);
			connect(updater, SIGNAL(connectionLost()), this, SLOT(onConnectionLost()));
			connect(updater, SIGNAL(inverterModelChanged()), this, SLOT(onInverterModelChanged()));
		} else if (mDeviceInfo.deviceType != 0) {
			qInfo() << "Using legacy sunspec protocol: Fronius";
			FroniusSunspecUpdater *updater = new FroniusSunspecUpdater(
				limiter, mInverter, mInverterSettings, mSettings, mInverter);
			connect(updater, SIGNAL(connectionLost()), this, SLOT(onConnectionLost()));
			connect(updater, SIGNAL(inverterModelChanged()), this, SLOT(onInverterModelChanged()));
		} else {
			qInfo() << "Using legacy sunspec protocol: Generic";
			SunspecUpdater *updater = new SunspecUpdater(
				limiter, mInverter, mInverterSettings, mSettings, mInverter);
			connect(updater, SIGNAL(connectionLost()), this, SLOT(onConnectionLost()));
			connect(updater, SIGNAL(inverterModelChanged()), this, SLOT(onInverterModelChanged()));
		}
	}
}

Inverter *InverterMediator::createInverter()
{
	int deviceInstance = mSettings->registerInverter(mDeviceInfo.uniqueId);
	if (deviceInstance < 0)
		return 0;

	QString path = QString("pub/com.victronenergy.pvinverter.pv_%1").arg(
		mDeviceInfo.uniqueId.replace(QRegularExpression("[^A-Za-z0-9_-]"), "_"));
	VeQItem *root = VeQItems::getRoot()->itemGetOrCreate(path, false);
	Inverter *inverter;
	if (mDeviceInfo.deviceType != 0) {
		// Fronius inverters have a deviceType (obtained through the initial solarAPI detection)
		inverter = new FroniusInverter(root, mDeviceInfo, deviceInstance, this);
	} else {
		inverter = new Inverter(root, mDeviceInfo, deviceInstance, this);
	}
	connect(inverter, SIGNAL(customNameChanged()), this, SLOT(onInverterCustomNameChanged()));
	connect(inverter, SIGNAL(positionChanged()), this, SLOT(onInverterPositionChanged()));
	return inverter;
}
