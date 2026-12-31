// Tests for the tracker values (/Pv/<n>/V, /I, /P) of SunSpec model 160.
//
// The real SunspecDetector and SunspecUpdater run against an in-process mock
// Modbus TCP server on the loopback address, which serves a register image
// (function code 3 only).
//
// All register data here is MOCK DATA. The one exception is the SMA tracker
// window in RealSmaTrackerWindow, a copy of a read from a real SMA STP8.0-3AV-40
// (fw 4.00.06.R). The serial number is a placeholder.

#include <functional>
#include <memory>
#include <gtest/gtest.h>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHash>
#include <QHostAddress>
#include <QList>
#include <QPair>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QVector>
#include <veutil/qt/ve_qitem.hpp>
#include "abstract_detector.h"
#include "defines.h"
#include "inverter.h"
#include "inverter_settings.h"
#include "products.h"
#include "settings.h"
#include "sunspec_detector.h"
#include "sunspec_updater.h"
#include "test_helper.h"
#include "ve_service.h"

namespace {

const int BaseAddress = 40000;
const int ImageSize = 2000; // Registers, covers the longest chain used here
const quint8 UnitId = 126;
const char *MockSerial = "MOCK-0001";

// MOCK DATA, copied from a read of a real device: model 160 registers
// 40623-40662, the window the updater reads for SMA. Tracker 0 is 0.2 A, 456 V,
// 70 W; tracker 1 is 0.2 A, 487 V, 80 W.
const quint16 RealSmaTrackerWindow[40] = {
	65535, 0, 1, 0, 0, 0, 2, 65535, 1, 0, 0, 0, 0, 0, 0, 0, 0, 2, 456, 7,
	0, 0, 65535, 65535, 32768, 65535, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 2, 487, 8 };

// A tracker as it is encoded in the image: DCA, DCV and DCW raw values.
struct Tracker {
	quint16 dca;
	quint16 dcv;
	quint16 dcw;
};

// Register image served by the mock, addressed by absolute register. Only
// the parts that are set are non-zero.
class RegisterImage
{
public:
	RegisterImage():
		mRegisters(ImageSize, 0),
		mNext(BaseAddress + 2)
	{
		set(BaseAddress, QVector<quint16>() << 0x5375 << 0x6E53); // "SunS"
	}

	// Adds a model header with a zeroed body, returns the address of the ID.
	int addModel(int id, int length)
	{
		const int address = mNext;
		set(address, QVector<quint16>() << id << length);
		mNext = address + length + 2;
		return address;
	}

	// Writes the end-of-models marker after the last model.
	void endModels()
	{
		set(mNext, QVector<quint16>() << 0xFFFF << 0);
	}

	void set(int address, const QVector<quint16> &values)
	{
		for (int i=0; i < values.size(); ++i) {
			const int index = address - BaseAddress + i;
			if (index >= 0 && index < mRegisters.size())
				mRegisters[index] = values[i];
		}
	}

	// Two characters per register, zero padded.
	void setString(int address, const QString &text, int registers)
	{
		const QByteArray bytes = text.toLatin1().leftJustified(registers * 2, '\0', true);
		QVector<quint16> values;
		for (int i=0; i < registers; ++i) {
			values.append(static_cast<quint16>(
				(static_cast<quint8>(bytes[2 * i]) << 8) | static_cast<quint8>(bytes[2 * i + 1])));
		}
		set(address, values);
	}

	quint16 read(int address) const
	{
		const int index = address - BaseAddress;
		return (index >= 0 && index < mRegisters.size()) ? mRegisters[index] : 0;
	}

private:
	QVector<quint16> mRegisters;
	int mNext;
};

// Writes the identity of model 1 at address, the serial number is a placeholder.
void addIdentity(RegisterImage &image, int address, const QString &manufacturer,
	const QString &model, const QString &firmware)
{
	image.setString(address + 2, manufacturer, 16);
	image.setString(address + 18, model, 16);
	image.setString(address + 42, firmware, 8);
	image.setString(address + 50, MockSerial, 16);
}

// Adds model 160 with the given trackers and raw scale factors. Returns the
// address of the model. Registers not described here are zero.
int addTrackerModel(RegisterImage &image, const QVector<Tracker> &trackers,
	quint16 dcaSf, quint16 dcvSf, quint16 dcwSf)
{
	const int count = trackers.size();
	const int address = image.addModel(160, 8 + 20 * count);
	// Body index k is model offset k + 2, the fixed block is offsets 2-9
	QVector<quint16> body(8 + 20 * count, 0);
	body[0] = dcaSf;
	body[1] = dcvSf;
	body[2] = dcwSf;
	body[6] = static_cast<quint16>(count); // N
	body[7] = 0xFFFF; // TmsPer, not implemented
	for (int i=0; i < count; ++i) {
		const int b = 8 + 20 * i; // Body index of tracker i's block (model offset 10 + 20 * i)
		body[b] = static_cast<quint16>(i + 1); // ID
		body[b + 9] = trackers[i].dca;
		body[b + 10] = trackers[i].dcv;
		body[b + 11] = trackers[i].dcw;
		body[b + 14] = 0xFFFF; // Tms, not implemented
		body[b + 15] = 0xFFFF;
		body[b + 16] = 0x8000; // Tmp, not implemented
		body[b + 17] = 0xFFFF; // DCSt, not implemented
	}
	image.set(address + 2, body);
	return address;
}

// A short chain (model 1, 103, 160) with synthetic trackers.
int addSyntheticChain(RegisterImage &image, const QString &manufacturer,
	const QVector<Tracker> &trackers, quint16 dcaSf = 0xFFFF, quint16 dcvSf = 0,
	quint16 dcwSf = 0)
{
	addIdentity(image, image.addModel(1, 66), manufacturer, "MOCK-MODEL", "0.0.0");
	image.addModel(103, 50);
	const int address = addTrackerModel(image, trackers, dcaSf, dcvSf, dcwSf);
	image.endModels();
	return address;
}

// The model chain as seen on the real device: the model ids and lengths from
// the device dump. Bodies are zero, except the identity (model 1) and the
// tracker window of model 160, which is real data. Returns the address of model 160.
int addRealChain(RegisterImage &image)
{
	static const int Models[][2] = {
		{1, 66}, {11, 13}, {12, 98}, {103, 50}, {120, 26}, {121, 30}, {122, 44},
		{123, 24}, {64870, 250}, {160, 48}, {701, 153}, {702, 50}, {703, 17},
		{704, 65}, {705, 65}, {706, 55}, {707, 141}, {708, 141}, {709, 135},
		{710, 135}, {711, 32}, {712, 52}, {714, 68} };
	int trackerModel = 0;
	for (const auto &model: Models) {
		const int address = image.addModel(model[0], model[1]);
		if (model[0] == 1)
			addIdentity(image, address, "SMA", "STP8.0-3AV-40", "4.00.06.R");
		if (model[0] == 160) {
			trackerModel = address;
			image.set(address + 2, QVector<quint16>(RealSmaTrackerWindow,
				RealSmaTrackerWindow + 40));
		}
	}
	image.endModels();
	return trackerModel;
}

quint16 be16(const QByteArray &data, int offset)
{
	return static_cast<quint16>((static_cast<quint8>(data[offset]) << 8) |
		static_cast<quint8>(data[offset + 1]));
}

// Mock Modbus TCP server. Serves function code 3 from a RegisterImage and
// records every request. Other function codes get an illegal function response.
class MockModbusServer
{
public:
	explicit MockModbusServer(RegisterImage &image):
		mImage(image),
		mServer(new QTcpServer)
	{
		EXPECT_TRUE(mServer->listen(QHostAddress::LocalHost));
		QObject::connect(mServer.get(), &QTcpServer::newConnection, [this]() {
			while (QTcpSocket *socket = mServer->nextPendingConnection()) {
				socket->setParent(mServer.get());
				QObject::connect(socket, &QTcpSocket::readyRead, [this, socket]() {
					onReadyRead(socket);
				});
				QObject::connect(socket, &QTcpSocket::disconnected, [this, socket]() {
					mBuffers.remove(socket);
					socket->deleteLater();
				});
			}
		});
	}

	quint16 port() const
	{
		return mServer->serverPort();
	}

	// The next times the read at address is requested, answer with an exception.
	void failReads(int address, int times)
	{
		mFailures[address] = times;
	}

	// The next times the read at address is requested, close the connection instead.
	void dropOnRead(int address, int times)
	{
		mDrops[address] = times;
	}

	int injectedFaults() const
	{
		return mInjected;
	}

	int unsupportedRequests() const
	{
		return mUnsupported;
	}

	int countReads(int start, int count) const
	{
		int n = 0;
		for (const QPair<int, int> &read: mReads) {
			if (read.first == start && read.second == count)
				++n;
		}
		return n;
	}

private:
	void onReadyRead(QTcpSocket *socket)
	{
		QByteArray &buffer = mBuffers[socket];
		buffer.append(socket->readAll());
		while (buffer.size() >= 8) {
			const int length = be16(buffer, 4) + 6;
			if (buffer.size() < length)
				return;
			const QByteArray request = buffer.left(length);
			buffer.remove(0, length);
			if (!respond(socket, request))
				return; // Connection dropped
		}
	}

	// Returns false if the connection was dropped.
	bool respond(QTcpSocket *socket, const QByteArray &request)
	{
		if (static_cast<quint8>(request[7]) != 3) {
			++mUnsupported;
			socket->write(exception(request, 1)); // Illegal function
			return true;
		}
		const int start = be16(request, 8);
		const int count = be16(request, 10);
		mReads.append(qMakePair(start, count));
		if (mDrops.value(start) > 0) {
			--mDrops[start];
			++mInjected;
			socket->abort();
			return false;
		}
		if (mFailures.value(start) > 0) {
			--mFailures[start];
			++mInjected;
			socket->write(exception(request, 4)); // Slave device failure
			return true;
		}
		if (count < 1 || count > 125 || start < BaseAddress ||
				start + count > BaseAddress + ImageSize) {
			socket->write(exception(request, 2)); // Illegal data address
			return true;
		}
		QByteArray pdu;
		pdu.append(static_cast<char>(3));
		pdu.append(static_cast<char>(count * 2));
		for (int i=0; i < count; ++i) {
			const quint16 value = mImage.read(start + i);
			pdu.append(static_cast<char>(value >> 8));
			pdu.append(static_cast<char>(value & 0xFF));
		}
		socket->write(header(request, pdu.size()) + pdu);
		return true;
	}

	// Transaction id and unit id are echoed, the length covers unit id and PDU.
	static QByteArray header(const QByteArray &request, int pduSize)
	{
		QByteArray result = request.left(2);
		result.append(QByteArray(2, '\0'));
		const int length = pduSize + 1;
		result.append(static_cast<char>(length >> 8));
		result.append(static_cast<char>(length & 0xFF));
		result.append(request[6]);
		return result;
	}

	static QByteArray exception(const QByteArray &request, quint8 code)
	{
		QByteArray pdu;
		pdu.append(static_cast<char>(request[7] | 0x80));
		pdu.append(static_cast<char>(code));
		return header(request, pdu.size()) + pdu;
	}

	RegisterImage &mImage;
	QHash<QTcpSocket *, QByteArray> mBuffers;
	QList<QPair<int, int> > mReads;
	QHash<int, int> mFailures;
	QHash<int, int> mDrops;
	int mInjected = 0;
	int mUnsupported = 0;
	// Last, so it is destroyed first: closing its sockets still uses mBuffers
	std::unique_ptr<QTcpServer> mServer;
};

// Adds the paths below root that have a valid value, as D-Bus would publish them.
void collectValidPaths(VeQItem *item, const QString &prefix, QStringList &paths)
{
	const VeQItem::Children &children = item->itemChildren();
	for (VeQItem::Children::const_iterator it = children.constBegin();
			it != children.constEnd(); ++it) {
		const QString path = prefix.isEmpty() ? it.key() : prefix + "/" + it.key();
		if (it.value()->getValue().isValid())
			paths.append(path);
		collectValidPaths(it.value(), path, paths);
	}
}

class SunspecTrackerTest : public testing::Test
{
protected:
	void SetUp() override
	{
		mProducer.reset(new VeProducer(VeQItems::getRoot(), "sunspec_test"));
		mSubscriber.reset(new VeQItemProducer(VeQItems::getRoot(), "sunspec_test_sub"));
	}

	void TearDown() override
	{
		mUpdater.reset();
		mInverter.reset();
		mGlobalSettings.reset();
		mSettings.reset();
		mServer.reset();
		mDetector.reset();
		mSubscriber.reset();
		mProducer.reset();
	}

	// Starts the mock server on the image and detects the inverter, as dbus-fronius does.
	void detect()
	{
		mServer.reset(new MockModbusServer(mImage));
		mDetector.reset(new SunspecDetector(mServer->port(), UnitId));
		DetectorReply *reply = mDetector->start("127.0.0.1", 5000);
		ASSERT_TRUE(reply != nullptr);
		mDetected = false;
		QObject::connect(reply, &DetectorReply::deviceFound, [this](const DeviceInfo &info) {
			mInfo = info;
			mDetected = true;
		});
		QEventLoop loop;
		QObject::connect(reply, &DetectorReply::finished, &loop, &QEventLoop::quit);
		QTimer::singleShot(10000, &loop, &QEventLoop::quit);
		loop.exec();
		ASSERT_TRUE(mDetected) << "no inverter detected";
	}

	// Creates the inverter and the updater for the detected device.
	void createInverter()
	{
		VeQItem *root = mProducer->services()->itemGetOrCreate("com.victronenergy.pvinverter.sunspec_test");
		mInverter.reset(new Inverter(root, mInfo, 123));
		mSettings.reset(new InverterSettings(mSubscriber->services()->itemGetOrCreate(
			"com.victronenergy.settings/Settings/Fronius/I123")));
		mGlobalSettings.reset(new Settings(mSubscriber->services()->itemGetOrCreate(
			"com.victronenergy.settings/Settings/Fronius")));
		mUpdater.reset(new SunspecUpdater(nullptr, mInverter.get(), mSettings.get(),
			mGlobalSettings.get()));
	}

	bool waitFor(const std::function<bool()> &condition, int timeout = 10000)
	{
		QElapsedTimer timer;
		timer.start();
		while (!condition() && timer.elapsed() < timeout)
			qWait(50);
		return condition();
	}

	// Waits until the mock has served the read at least times, then lets the
	// updater process the reply.
	bool waitForReads(int start, int count, int times)
	{
		const bool ok = waitFor([this, start, count, times]() {
			return mServer->countReads(start, count) >= times;
		});
		qWait(200);
		return ok;
	}

	QVariant value(const QString &path)
	{
		return mInverter->root()->itemGetOrCreate(path, true)->getValue();
	}

	QString text(const QString &path)
	{
		return mInverter->root()->itemGetOrCreate(path, true)->getText();
	}

	double number(const QString &path)
	{
		return value(path).toDouble();
	}

	// All published /Pv paths, sorted.
	QStringList publishedPvPaths()
	{
		QStringList paths;
		collectValidPaths(mInverter->root(), QString(), paths);
		QStringList pv;
		for (const QString &path: paths) {
			if (path.startsWith("Pv/"))
				pv.append(path);
		}
		pv.sort();
		return pv;
	}

	void expectTracker(int i, double amps, double volts, double watts)
	{
		const QString path = QString("Pv/%1/").arg(i);
		EXPECT_NEAR(amps, number(path + "I"), 1e-9) << path.toLatin1().constData();
		EXPECT_NEAR(volts, number(path + "V"), 1e-9) << path.toLatin1().constData();
		EXPECT_NEAR(watts, number(path + "P"), 1e-9) << path.toLatin1().constData();
	}

	// Trackers i = 0..trackers-1 with DCA = 10 + i (x 0.1 A), DCV = 400 + i and
	// DCW = 100 + i. Checks the first 'published' of them.
	void checkSmaTrackers(int trackers, int published)
	{
		QVector<Tracker> list;
		for (int i=0; i < trackers; ++i) {
			Tracker t = {static_cast<quint16>(10 + i), static_cast<quint16>(400 + i),
				static_cast<quint16>(100 + i)};
			list.append(t);
		}
		const int model = addSyntheticChain(mImage, "SMA", list);
		detect();
		ASSERT_EQ(published, mInfo.numberOfTrackers);
		createInverter();
		ASSERT_TRUE(waitForReads(model + 2, 20 * published, 1));
		QStringList expected;
		for (int i=0; i < published; ++i) {
			expectTracker(i, (10 + i) * 0.1, 400 + i, 100 + i);
			expected << QString("Pv/%1/I").arg(i) << QString("Pv/%1/P").arg(i)
				<< QString("Pv/%1/V").arg(i);
		}
		expected.sort();
		EXPECT_EQ(expected, publishedPvPaths());
	}

	// Changes the raw DCV of tracker i in the image.
	void setTrackerVoltage(int model, int i, quint16 raw)
	{
		// The block of tracker i starts at model offset 10 + 20 * i, DCV is at +10
		mImage.set(model + 20 + 20 * i, QVector<quint16>() << raw);
	}

	// Polls the path until it has the new value. Meanwhile the value must always
	// be either the old or the new one, never invalid or anything else.
	void expectNoGarbageUntil(const QString &path, double oldValue, double newValue)
	{
		bool garbage = false;
		QElapsedTimer timer;
		timer.start();
		while (number(path) != newValue && timer.elapsed() < 20000) {
			const QVariant v = value(path);
			if (!v.isValid() || (v.toDouble() != oldValue && v.toDouble() != newValue))
				garbage = true;
			qWait(100);
		}
		EXPECT_FALSE(garbage) << path.toLatin1().constData();
		EXPECT_EQ(newValue, number(path));
	}

	RegisterImage mImage;
	std::unique_ptr<MockModbusServer> mServer;
	std::unique_ptr<SunspecDetector> mDetector;
	bool mDetected = false;
	DeviceInfo mInfo;
	std::unique_ptr<VeProducer> mProducer;
	std::unique_ptr<VeQItemProducer> mSubscriber;
	std::unique_ptr<Inverter> mInverter;
	std::unique_ptr<InverterSettings> mSettings;
	std::unique_ptr<Settings> mGlobalSettings;
	std::unique_ptr<SunspecUpdater> mUpdater;
};

} // namespace

// MOCK DATA, real tracker window. The SMA window starts at DCA_SF (40623) and
// covers 2 x 20 registers, the only requests the mock must see are FC3.
TEST_F(SunspecTrackerTest, SmaRealFixtureTwoTrackers)
{
	const int model = addRealChain(mImage);
	ASSERT_EQ(40621, model); // Address of model 160 on the real device
	detect();
	EXPECT_EQ(VE_PROD_ID_PV_INVERTER_SMA, mInfo.productId);
	EXPECT_EQ(2, mInfo.numberOfTrackers);
	QList<quint16> models;
	models << 1 << 11 << 12 << 103 << 120 << 121 << 122 << 123 << 64870 << 160 << 701
		<< 702 << 703 << 704 << 705 << 706 << 707 << 708 << 709 << 710 << 711 << 712 << 714;
	EXPECT_EQ(models, mInfo.sunspecModels);
	createInverter();
	ASSERT_TRUE(waitForReads(40623, 40, 1));
	EXPECT_EQ(0, mServer->unsupportedRequests());
	expectTracker(0, 0.2, 456, 70);
	expectTracker(1, 0.2, 487, 80);
	EXPECT_EQ(QString("456.0V"), text("Pv/0/V"));
	EXPECT_EQ(QString("0.2A"), text("Pv/0/I"));
	EXPECT_EQ(QString("70W"), text("Pv/0/P"));
	EXPECT_EQ(QString("487.0V"), text("Pv/1/V"));
	EXPECT_EQ(QString("0.2A"), text("Pv/1/I"));
	EXPECT_EQ(QString("80W"), text("Pv/1/P"));
	// DCSt is not published, neither are the registers after DCV/DCW
	EXPECT_EQ(QStringList() << "Pv/0/I" << "Pv/0/P" << "Pv/0/V" << "Pv/1/I" << "Pv/1/P"
		<< "Pv/1/V", publishedPvPaths());
}

// A single tracker is handled as for any other manufacturer: no current, and
// the window starts at DCV_SF (offset 3) with 19 registers.
TEST_F(SunspecTrackerTest, SmaOneTrackerUnchanged)
{
	Tracker t = {20, 400, 100};
	const int model = addSyntheticChain(mImage, "SMA", QVector<Tracker>() << t);
	detect();
	createInverter();
	ASSERT_TRUE(waitForReads(model + 3, 19, 1));
	EXPECT_EQ(0, mServer->countReads(model + 2, 20));
	EXPECT_EQ(QString("400.0V"), text("Pv/0/V"));
	EXPECT_EQ(QString("100W"), text("Pv/0/P"));
	EXPECT_EQ(QStringList() << "Pv/0/P" << "Pv/0/V", publishedPvPaths());
}

TEST_F(SunspecTrackerTest, SmaFourTrackers)
{
	checkSmaTrackers(4, 4);
}

TEST_F(SunspecTrackerTest, SmaSixTrackers)
{
	checkSmaTrackers(6, 6);
}

TEST_F(SunspecTrackerTest, SmaSevenTrackersCappedAtSix)
{
	checkSmaTrackers(7, 6);
}

// 0xFFFF means not implemented: no value is published for that tracker.
TEST_F(SunspecTrackerTest, SmaNotImplementedValueNotPublished)
{
	QVector<Tracker> list;
	Tracker unimplemented = {0xFFFF, 0xFFFF, 0xFFFF};
	Tracker ok = {20, 401, 102};
	list << unimplemented << ok;
	const int model = addSyntheticChain(mImage, "SMA", list);
	detect();
	createInverter();
	ASSERT_TRUE(waitForReads(model + 2, 40, 1));
	EXPECT_FALSE(value("Pv/0/I").isValid());
	EXPECT_FALSE(value("Pv/0/V").isValid());
	EXPECT_FALSE(value("Pv/0/P").isValid());
	expectTracker(1, 2.0, 401, 102);
	EXPECT_EQ(QStringList() << "Pv/1/I" << "Pv/1/P" << "Pv/1/V", publishedPvPaths());
}

// A 0x8000 scale factor is not implemented: the current is not published, the
// voltage and power have their own scale factors and are unaffected.
TEST_F(SunspecTrackerTest, SmaScaleFactorNotImplementedNoCurrent)
{
	QVector<Tracker> list;
	Tracker t0 = {20, 456, 70};
	Tracker t1 = {30, 487, 80};
	list << t0 << t1;
	const int model = addSyntheticChain(mImage, "SMA", list, 0x8000, 0, 0);
	detect();
	createInverter();
	ASSERT_TRUE(waitForReads(model + 2, 40, 1));
	EXPECT_FALSE(value("Pv/0/I").isValid());
	EXPECT_FALSE(value("Pv/1/I").isValid());
	EXPECT_NEAR(456, number("Pv/0/V"), 1e-9);
	EXPECT_NEAR(70, number("Pv/0/P"), 1e-9);
	EXPECT_NEAR(487, number("Pv/1/V"), 1e-9);
	EXPECT_NEAR(80, number("Pv/1/P"), 1e-9);
	EXPECT_EQ(QStringList() << "Pv/0/P" << "Pv/0/V" << "Pv/1/P" << "Pv/1/V",
		publishedPvPaths());
}

TEST_F(SunspecTrackerTest, SmaScaleFactorsApplied)
{
	QVector<Tracker> list;
	Tracker t = {500, 4567, 7};
	list << t << t;
	// DCA_SF -2, DCV_SF -1, DCW_SF +2
	const int model = addSyntheticChain(mImage, "SMA", list, 0xFFFE, 0xFFFF, 2);
	detect();
	createInverter();
	ASSERT_TRUE(waitForReads(model + 2, 40, 1));
	EXPECT_EQ(QString("5.0A"), text("Pv/0/I"));
	EXPECT_EQ(QString("456.7V"), text("Pv/0/V"));
	EXPECT_EQ(QString("700W"), text("Pv/0/P"));
}

// The connection drops during a tracker read. The values must not become
// garbage, and the updater must reconnect and read the new value.
TEST_F(SunspecTrackerTest, SmaCommunicationDropNoGarbageRecovers)
{
	QVector<Tracker> list;
	Tracker t = {20, 400, 100};
	list << t << t;
	const int model = addSyntheticChain(mImage, "SMA", list);
	detect();
	createInverter();
	ASSERT_TRUE(waitForReads(model + 2, 40, 1));
	ASSERT_EQ(QString("400.0V"), text("Pv/0/V"));
	setTrackerVoltage(model, 0, 410);
	mServer->dropOnRead(model + 2, 1);
	expectNoGarbageUntil("Pv/0/V", 400, 410);
	EXPECT_EQ(1, mServer->injectedFaults());
}

// A tracker read is answered with an exception. Same expectations as the drop.
TEST_F(SunspecTrackerTest, SmaExceptionNoGarbageRecovers)
{
	QVector<Tracker> list;
	Tracker t = {20, 400, 100};
	list << t << t;
	const int model = addSyntheticChain(mImage, "SMA", list);
	detect();
	createInverter();
	ASSERT_TRUE(waitForReads(model + 2, 40, 1));
	ASSERT_EQ(QString("400.0V"), text("Pv/0/V"));
	setTrackerVoltage(model, 0, 410);
	mServer->failReads(model + 2, 1);
	expectNoGarbageUntil("Pv/0/V", 400, 410);
	EXPECT_EQ(1, mServer->injectedFaults());
}

TEST_F(SunspecTrackerTest, SmaWithoutModel160NoPvPaths)
{
	addIdentity(mImage, mImage.addModel(1, 66), "SMA", "MOCK-MODEL", "0.0.0");
	mImage.addModel(103, 50);
	mImage.endModels();
	detect();
	EXPECT_EQ(0, mInfo.numberOfTrackers);
	createInverter();
	ASSERT_TRUE(waitFor([this]() { return value("Ac/Power").isValid(); }));
	EXPECT_TRUE(publishedPvPaths().isEmpty());
}

// Only SMA publishes /Pv/<n>/I. Other manufacturers keep the old read window:
// DCV_SF at model offset 3, 20 * n - 1 registers.
TEST_F(SunspecTrackerTest, FroniusNoCurrentAndReadWindowUnchanged)
{
	QVector<Tracker> list;
	Tracker t0 = {20, 400, 100};
	Tracker t1 = {30, 401, 101};
	list << t0 << t1;
	const int model = addSyntheticChain(mImage, "Fronius", list);
	detect();
	createInverter();
	ASSERT_TRUE(waitForReads(model + 3, 39, 1));
	EXPECT_EQ(0, mServer->countReads(model + 2, 40));
	EXPECT_EQ(QString("400.0V"), text("Pv/0/V"));
	EXPECT_EQ(QString("100W"), text("Pv/0/P"));
	EXPECT_EQ(QStringList() << "Pv/0/P" << "Pv/0/V" << "Pv/1/P" << "Pv/1/V",
		publishedPvPaths());
}
