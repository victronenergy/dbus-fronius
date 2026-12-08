#include <QTimer>
#include "inverter_gateway.h"
#include "abstract_detector.h"
#include "settings.h"
#include "fronius_udp_detector.h"
#include "sunspec_updater.h"

static const int MaxSimultaneousRequests = 64;

// Minutes between full scans while a known PV-inverter is missing. After the
// last step, keep scanning at that interval.
static const int BackoffMinutes[] = { 1, 5, 15, 30, 60 };
static const int BackoffSteps = sizeof(BackoffMinutes) / sizeof(BackoffMinutes[0]);

InverterGateway::InverterGateway(Settings *settings, QObject *parent) :
	QObject(parent),
	mSettings(settings),
	mTimer(new QTimer(this)),
	mUdpDetector(new FroniusUdpDetector(this)),
	mAutoDetect(false),
	mSearching(false),
	mBackoffStep(0),
	mScanType(None)
{
	Q_ASSERT(settings != 0);
	mTimer->setInterval(60000);
	connect(mTimer, SIGNAL(timeout()), this, SLOT(onTimer()));
	connect(mUdpDetector, SIGNAL(finished()), this, SLOT(continueScan()));
}

void InverterGateway::addDetector(AbstractDetector *detector) {
	mDetectors.append(detector);
}

void InverterGateway::clearDetectors()
{
	mDetectors.clear();
}

bool InverterGateway::autoDetect() const
{
	return mAutoDetect;
}

void InverterGateway::setAutoDetect(bool b)
{
	if (mAutoDetect == b)
		return;
	mAutoDetect = b;
	emit autoDetectChanged();
}

int InverterGateway::scanProgress() const
{
	return mAutoDetect ? mAddressGenerator.progress(mActiveHosts.count()) : 100;
}

void InverterGateway::initializeSettings()
{
	disconnect(mSettings, SIGNAL(portNumberChanged()), 0, 0);
	connect(mSettings, SIGNAL(portNumberChanged()), this, SLOT(onPortNumberChanged()));
	disconnect(mSettings, SIGNAL(ipAddressesChanged()), 0, 0);
	connect(mSettings, SIGNAL(ipAddressesChanged()), this, SLOT(onIpAddressesChanged()));
}

void InverterGateway::startDetection()
{
	// startDetection is called as soon as localsettings comes up. So this
	// is a good spot to start our period re-scan timer.
	mTimer->start();

	// Don't interrupt a scan in progress, it would cut a full scan short.
	// The timer will start the next one.
	if (mScanType > None)
		return;

	// Do a priorityScan, followed by a fullScan if not all hosts are found
	scan(TryPriority);
}

void InverterGateway::fullScan()
{
	scan(Full);
}

void InverterGateway::scan(enum ScanType scanType)
{
	mScanType = scanType;
	mDevicesFound.clear();
	setAutoDetect(mScanType == Full);

	// Do a UDP scan if a full scan was requested, or on the periodic priority
	// scan (but only if autoScan permitted).
	mUdpDetector->reset();
	if ((scanType == Full) || ((scanType == TryPriority) && mSettings->autoScan())) {
		mUdpDetector->start();
	} else {
		continueScan();
	}
}

void InverterGateway::continueScan()
{
	// Start with any addresses found by the fast UDP scan.
	QList<QHostAddress> addresses = mUdpDetector->devicesFound();

	// Initialise address generator with priority addresses
	foreach (QHostAddress a, mSettings->ipAddresses() + mSettings->knownIpAddresses()) {
		if (!addresses.contains(a)) {
			addresses.append(a);
		}
	}

	// If priority scan and no known PV-inverters, then we're done
	if (mScanType == Priority && addresses.isEmpty()) {
		scanFinished();
		return;
	}

	qDebug() << "Starting IP scan (" << mScanType << ")";
	mAddressGenerator.setPriorityAddresses(addresses);
	mAddressGenerator.setPriorityOnly(mScanType != Full);
	mAddressGenerator.reset();

	while (mActiveHosts.size() < MaxSimultaneousRequests && mAddressGenerator.hasNext()) {
		QString host = mAddressGenerator.next().toString();
		qDebug() << "Starting scan for" << host;
		scanHost(host);
	}

	// If no host scan was started, onDetectionDone will never be called, so
	// finish the scan here. Otherwise mScanType stays set and the periodic
	// scan never runs again.
	if (mActiveHosts.isEmpty())
		scanFinished();
}

void InverterGateway::scanHost(QString hostName)
{
	HostScan *host = new HostScan(mDetectors, hostName);
	mActiveHosts.append(host);
	connect(host, SIGNAL(finished()), this, SLOT(onDetectionDone()));
	connect(host, SIGNAL(deviceFound(const DeviceInfo &)),
			this, SLOT(onInverterFound(const DeviceInfo &)));
	host->scan();
}

void InverterGateway::onInverterFound(const DeviceInfo &deviceInfo)
{
	QHostAddress addr(deviceInfo.hostName);
	mDevicesFound.insert(addr);

	// If the found address is already in the list of manually configured
	// addresses, do not append it to the list of discovered addresses.
	if (!mSettings->ipAddresses().contains(addr)) {
		QList<QHostAddress> addresses = mSettings->knownIpAddresses();
		if (!addresses.contains(addr)) {
			addresses.append(addr);
			mSettings->setKnownIpAddresses(addresses);
		}
	}
	emit inverterFound(deviceInfo);
}

void InverterGateway::onDetectionDone()
{
	HostScan *host = static_cast<HostScan *>(sender());
	qDebug() << "Done scanning" << host->hostName();
	mActiveHosts.removeOne(host);
	host->deleteLater();
	updateScanProgress();

	if (mScanType > None && mAddressGenerator.hasNext()) {
		// Scan the next available host
		scanHost(mAddressGenerator.next().toString());
	} else if (mActiveHosts.isEmpty()) {
		scanFinished();
	}
}

void InverterGateway::scanFinished()
{
	// A host scan can finish synchronously from within continueScan, so
	// this may be called a second time for the same scan.
	if (mScanType == None)
		return;

	enum ScanType scanType = mScanType;
	mScanType = None;

	// Did we get what we came for? For full and priority scans, this is it.
	// For TryPriority scans, we switch to a full scan if we're a few
	// piggies short, and if autoScan is enabled.
	if ((scanType == TryPriority) && mSettings->autoScan()) {
		QList<QHostAddress> addressList = mSettings->knownIpAddresses();
		QSet<QHostAddress> addresses = QSet<QHostAddress>(addressList.begin(), addressList.end());

		// The detectors skip an inverter we are already connected to, so
		// it is not in mDevicesFound, but it is not missing either.
		foreach (const QHostAddress &a, addresses) {
			if (SunspecUpdater::hasConnectionTo(a.toString()))
				mDevicesFound.insert(a);
		}

		// If not all devices were found, do full scans on a backoff
		// schedule until they are, so that a PV-inverter that changed IP
		// address is found again without flooding the network.
		if ((addresses - mDevicesFound).isEmpty()) {
			if (mSearching)
				qInfo() << "All devices found";
			mSearching = false;
		} else if (!mSearching) {
			mSearching = true;
			mBackoffStep = 0;
			mSinceSearch.start();
			qInfo() << "Not all devices found, full IP scan in"
				<< BackoffMinutes[0] << "minutes";
		} else {
			int minutes = BackoffMinutes[qMin(mBackoffStep, BackoffSteps - 1)];
			if (mSinceSearch.hasExpired(qint64(minutes) * 60000)) {
				mBackoffStep++;
				mSinceSearch.start();
				qInfo() << "Not all devices found, starting full IP scan";
				mScanType = Full;
				setAutoDetect(true);
				continueScan();
				return;
			}
		}
	}

	setAutoDetect(false);
	// Restart the timer to ensure at least 60 seconds space before
	// we scan again.
	mTimer->start();
	qDebug() << "Auto IP scan completed. Detection finished";
}

void InverterGateway::onPortNumberChanged()
{
	// If the port was changed, assume that the IP addresses did not, and
	// scan the priority addresses first, then fall back to a full scan.
	scan(TryPriority);
}

void InverterGateway::onIpAddressesChanged()
{
	// If the IP addresses changed, do a priority scan. That will scan
	// the new addresses too, and avoid a full scan.
	scan(Priority);
}

void InverterGateway::onTimer()
{
	// If we are in the middle of a sweep, don't start another one.
	if (mScanType > None)
		return;
	scan(TryPriority);
}

void InverterGateway::updateScanProgress()
{
	emit scanProgressChanged();
}

HostScan::HostScan(QList<AbstractDetector *> detectors, QString hostname, QObject *parent) :
	QObject(parent),
	mDetectors(detectors),
	mHostname(hostname)
{
}

void HostScan::scan()
{
	while (mDetectors.size()) {
		DetectorReply *reply = mDetectors.takeFirst()->start(mHostname, 15000);
		if (reply != 0) {
			connect(reply, SIGNAL(deviceFound(const DeviceInfo &)),
				this, SLOT(onDeviceFound(const DeviceInfo &)));
			connect(reply, SIGNAL(finished()), this, SLOT(continueScan()));
			return;
		}
	}

	emit finished();
}

void HostScan::continueScan() {
	DetectorReply *reply = static_cast<DetectorReply *>(sender());
	reply->deleteLater();
	scan(); // Try next detector
}

void HostScan::onDeviceFound(const DeviceInfo &deviceInfo)
{
	mDetectors.clear(); // Found an inverter on this host, we're done.
	emit deviceFound(deviceInfo);
}
