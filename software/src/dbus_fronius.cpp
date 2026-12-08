#include "dbus_fronius.h"
#include "defines.h"
#include "inverter_gateway.h"
#include "inverter_mediator.h"
#include "settings.h"
#include "solar_api_detector.h"
#include "sunspec_detector.h"
#include "ve_qitem_init_monitor.h"

DBusFronius::DBusFronius(QObject *parent) :
	VeService(VeQItems::getRoot()->itemGetOrCreate("pub/com.victronenergy.fronius"), parent),
	mSettings(new Settings(VeQItems::getRoot()->itemGetOrCreate("sub/com.victronenergy.settings/Settings/Fronius", false), this)),
	mAutoDetect(createItem("AutoDetect")),
	mScanProgress(createItem("ScanProgress")),
	mGateway(new InverterGateway(mSettings, this))
{
	connect(mGateway, SIGNAL(inverterFound(DeviceInfo)), this, SLOT(onInverterFound(DeviceInfo)));
	connect(mGateway, SIGNAL(autoDetectChanged()), this, SLOT(onAutoDetectChanged()));
	connect(mGateway, SIGNAL(scanProgressChanged()), this, SLOT(onScanProgressChanged()));
	connect(mGateway, SIGNAL(scanCompleted()), this, SLOT(onScanCompleted()));

	VeQItemInitMonitor::monitor(mSettings->root(), this, SLOT(onSettingsInitialized()));
	registerService();
}

void DBusFronius::startDetection()
{
	mGateway->startDetection();
}

int DBusFronius::handleSetValue(VeQItem *item, const QVariant &variant)
{
	if (item == mAutoDetect) {
		if (variant.toBool())
			mGateway->fullScan(); // This causes /AutoDetect to change to 1
		return 0;
	}
	return VeService::handleSetValue(item, variant);
}

void DBusFronius::onSettingsInitialized()
{
	mGateway->clearDetectors();
	mGateway->addDetector(new SolarApiDetector(mSettings, this));
	mGateway->addDetector(new SunspecDetector(126, this));

	// Add detectors on additional ports and ids
	for (QPair<int,quint8> p : mSettings->modbusAlternates()) {
		mGateway->addDetector(new SunspecDetector(p.first, p.second, this));
	}

	// Track future changes
	disconnect(mSettings, SIGNAL(modbusAlternatesChanged()), 0, 0);
	connect(mSettings, SIGNAL(modbusAlternatesChanged()), this, SLOT(onSettingsInitialized()));

	mGateway->initializeSettings();
	onScanProgressChanged();
	onAutoDetectChanged();
	startDetection();
}

void DBusFronius::onInverterFound(const DeviceInfo &deviceInfo)
{
	mFoundHosts.insert(deviceInfo.hostName);

	// Filter out inverters with storage, we don't want to support those.
	if (qIsFinite(deviceInfo.storageCapacity) && (deviceInfo.storageCapacity > 0)) {
		QString location = QString("%1@%2:%3").arg(deviceInfo.uniqueId).
			arg(deviceInfo.hostName).
			arg(deviceInfo.networkId);
		qInfo() << "Skipping storage inverter" << deviceInfo.productName << "@" << location;
		return;
	}


	// Check if any of our mediators know about this inverter already
	foreach (InverterMediator *m, mMediators) {
		if (m->processNewInverter(deviceInfo))
			return;
	}

	// Allocate a new one
	InverterMediator *m = new InverterMediator(deviceInfo, this, mSettings, this);
	mMediators.append(m);
}

void DBusFronius::onScanCompleted()
{
	// Update the known addresses once per scan. Add the address every
	// inverter we have seen is using; that keeps the address of one that is
	// offline. Drop an address an inverter moved away from, and one where a
	// device answered but that no inverter uses (the second address of an
	// inverter on both ethernet and Wi-Fi), unless an inverter is still
	// there (several inverters behind one Fronius Datamanager).
	QSet<QString> inUse;
	QSet<QString> drop = mFoundHosts;
	foreach (InverterMediator *m, mMediators) {
		inUse.insert(m->hostName());
		QString movedFrom = m->takeMovedFrom();
		if (!movedFrom.isEmpty())
			drop.insert(movedFrom);
	}
	mFoundHosts.clear();
	drop -= inUse;

	// Manually configured addresses are scanned anyway, they are not
	// kept in the list of discovered addresses.
	QList<QHostAddress> manual = mSettings->ipAddresses();
	QList<QHostAddress> known = mSettings->knownIpAddresses();
	QList<QHostAddress> addresses;
	foreach (const QHostAddress &a, known) {
		if (drop.contains(a.toString()))
			qInfo() << "Removing" << a.toString() << "from known addresses";
		else
			addresses.append(a);
	}
	foreach (const QString &host, inUse) {
		QHostAddress a(host);
		if (!manual.contains(a) && !addresses.contains(a))
			addresses.append(a);
	}

	if (addresses != known)
		mSettings->setKnownIpAddresses(addresses);
}

void DBusFronius::onScanProgressChanged()
{
	produceDouble(mScanProgress, mGateway->scanProgress(), 0, "%");
}

void DBusFronius::onAutoDetectChanged()
{
	if (mGateway->autoDetect()) {
		produceValue(mAutoDetect, 1, "Busy");
		return;
	}
	produceValue(mAutoDetect, 0, "Idle");
}
