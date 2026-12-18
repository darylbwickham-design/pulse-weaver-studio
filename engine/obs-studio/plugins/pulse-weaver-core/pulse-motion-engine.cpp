#include "pulse-motion-engine.hpp"

#include "pulse-scene-item-ref.hpp"
#include "pulse-show-templates.hpp"
#include "../../shared/qt/PulseEditorCanvas.hpp"

#include <obs.h>

#include <graphics/matrix4.h>
#include <graphics/vec3.h>
#include <graphics/vec4.h>

#include <QActionGroup>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QInputDialog>
#include <QDialog>
#include <QDialogButtonBox>
#include <QPaintEngine>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QSlider>
#include <QStyleOptionToolButton>
#include <QStylePainter>
#include <QTabWidget>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QUuid>
#include <QVBoxLayout>
#include <QWindow>
#include <QWizard>
#include <QWizardPage>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <tuple>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace {

QString motionCollection();

class MotionSourceButton final : public QToolButton {
public:
	using QToolButton::QToolButton;

protected:
	void paintEvent(QPaintEvent *) override
	{
		QStyleOptionToolButton option;
		initStyleOption(&option);
		option.text = fontMetrics().elidedText(text(), Qt::ElideMiddle, std::max(0, width() - 18));
		QStylePainter(this).drawComplexControl(QStyle::CC_ToolButton, option);
	}
};

obs_source_t *motionSource(const QString &name)
{
	obs_source_t *source = obs_get_source_by_name(name.toUtf8().constData());
	if (!source) {
		OBSCanvasAutoRelease canvas = obs_get_canvas_by_name("Pulse Weaver Vertical");
		if (canvas) source = obs_canvas_get_source_by_name(canvas, name.toUtf8().constData());
	}
	return source;
}

double finiteNumber(const QJsonValue &value, double fallback = 0.0)
{
	const double number = value.toDouble(fallback);
	return std::isfinite(number) ? number : fallback;
}

double smoothStep(double value)
{
	value = std::clamp(value, 0.0, 1.0);
	return value * value * (3.0 - 2.0 * value);
}

bool motionGraphicSwitch(const QString &sourceName, obs_source_t *source = nullptr)
{
	if (source) {
		OBSDataAutoRelease metadata = obs_source_get_private_settings(source);
		// Explicit false means Move, including for a legacy graphic source name.
		if (metadata && obs_data_has_user_value(metadata, "pulseweaver.motion_graphic"))
			return obs_data_get_bool(metadata, "pulseweaver.motion_graphic");
	}
	const QString name = sourceName.toLower();
	if (name.endsWith("backdrop")) return true;
	if (source && std::strcmp(obs_source_get_id(source),"browser_source")==0 &&
	    (name.contains("alert") || name.contains("sticker"))) return true;
	static const QSet<QString> graphics{
		"brb scene", "stream ended", "lumia startiing", "lumia overlay",
		"chatty", "vert chatty", "whodatpalalerts", "whodatpallb",
		"whodatpal", "caption", "cheer1", "emotes", "follower",
		"shouty", "joyfull", "spiner"};
	return graphics.contains(name);
}

QString cleanName(QString name, const QString &fallback)
{
	name = name.trimmed();
	return name.isEmpty() ? fallback : name.left(120);
}

QString rawStageName(const QComboBox *selector, int index)
{
	if (!selector || index < 0 || index >= selector->count())
		return {};
	const QString stored = selector->itemData(index, Qt::UserRole + 1).toString();
	return stored.isEmpty() ? selector->itemText(index).section("  ·  ", 0, 0) : stored;
}

QJsonObject jsonObject(const QJsonValue &value)
{
	return value.isObject() ? value.toObject() : QJsonObject{};
}

} // namespace

namespace {

QPolygonF motionItemPolygon(obs_sceneitem_t *item)
{
	QPolygonF result;
	if (!item) return result;
	matrix4 transform;
	obs_sceneitem_get_box_transform(item, &transform);
	for (const QPointF &corner : {QPointF(0, 0), QPointF(1, 0), QPointF(1, 1), QPointF(0, 1)}) {
		vec3 value;
		vec3_set(&value, float(corner.x()), float(corner.y()), 0.0f);
		vec3_transform(&value, &value, &transform);
		result << QPointF(value.x, value.y);
	}
	return result;
}

bool motionItemContains(obs_sceneitem_t *item, const QPointF &canvasPoint)
{
	if (!item || !obs_sceneitem_visible(item)) return false;
	obs_source_t *source = obs_sceneitem_get_source(item);
	if (!source || !(obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO)) return false;
	matrix4 transform;
	obs_sceneitem_get_box_transform(item, &transform);
	if (!matrix4_inv(&transform, &transform)) return false;
	vec3 point;
	vec3_set(&point, float(canvasPoint.x()), float(canvasPoint.y()), 0.0f);
	vec3_transform(&point, &point, &transform);
	return point.x >= 0.0f && point.x <= 1.0f && point.y >= 0.0f && point.y <= 1.0f;
}

QPointF motionItemPoint(obs_sceneitem_t *item, const QPointF &canvasPoint)
{
	if (!item) return {0.5, 0.5};
	matrix4 transform;
	obs_sceneitem_get_box_transform(item, &transform);
	if (!matrix4_inv(&transform, &transform)) return {0.5, 0.5};
	vec3 point;
	vec3_set(&point, float(canvasPoint.x()), float(canvasPoint.y()), 0.0f);
	vec3_transform(&point, &point, &transform);
	return {std::clamp(double(point.x), 0.0, 1.0), std::clamp(double(point.y), 0.0, 1.0)};
}

QPointF motionCanvasPoint(obs_sceneitem_t *item, const QPointF &itemPoint)
{
	if (!item) return {};
	matrix4 transform;
	obs_sceneitem_get_box_transform(item, &transform);
	vec3 point;
	vec3_set(&point, float(itemPoint.x()), float(itemPoint.y()), 0.0f);
	vec3_transform(&point, &point, &transform);
	return {point.x, point.y};
}

void motionDrawLines(const QPolygonF &points, uint32_t color, bool loop = true)
{
	if (points.size() < 2) return;
	gs_render_start(true);
	const qsizetype edges = loop ? points.size() : points.size() / 2;
	for (qsizetype index = 0; index < edges; ++index) {
		const QPointF &from = loop ? points.at(index) : points.at(index * 2);
		const QPointF &to = loop ? points.at((index + 1) % points.size()) : points.at(index * 2 + 1);
		gs_vertex2f(float(from.x()), float(from.y()));
		gs_vertex2f(float(to.x()), float(to.y()));
	}
	gs_vertbuffer_t *lines = gs_render_save();
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_SOLID);
	gs_eparam_t *colorParam = gs_effect_get_param_by_name(effect, "color");
	gs_effect_set_color(colorParam, color);
	gs_load_vertexbuffer(lines);
	while (gs_effect_loop(effect, "Solid")) gs_draw(GS_LINES, 0, 0);
	gs_load_vertexbuffer(nullptr);
	gs_vertexbuffer_destroy(lines);
}

void motionDrawSolid(float left, float top, float right, float bottom, uint32_t color)
{
	gs_render_start(true);
	gs_vertex2f(left, top);
	gs_vertex2f(left, bottom);
	gs_vertex2f(right, top);
	gs_vertex2f(right, bottom);
	gs_vertbuffer_t *quad = gs_render_save();
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_SOLID);
	gs_eparam_t *colorParam = gs_effect_get_param_by_name(effect, "color");
	gs_effect_set_color(colorParam, color);
	gs_load_vertexbuffer(quad);
	while (gs_effect_loop(effect, "Solid")) gs_draw(GS_TRISTRIP, 0, 0);
	gs_load_vertexbuffer(nullptr);
	gs_vertexbuffer_destroy(quad);
}

} // namespace

class PulseMotionCanvas final : public QWidget {
public:
	using Interaction = std::function<void(qint64, const QPointF &, bool)>;

	explicit PulseMotionCanvas(QWidget *parent = nullptr) : QWidget(parent)
	{
		setAttribute(Qt::WA_PaintOnScreen);
		setAttribute(Qt::WA_StaticContents);
		setAttribute(Qt::WA_NoSystemBackground);
		setAttribute(Qt::WA_OpaquePaintEvent);
		setAttribute(Qt::WA_DontCreateNativeAncestors);
		setAttribute(Qt::WA_NativeWindow);
		setMinimumSize(240, 180);
		setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
		setCursor(Qt::CrossCursor);
		setMouseTracking(true);
		connect(windowHandle(), &QWindow::visibleChanged, this, [this](bool visible) {
			if (visible) QTimer::singleShot(0, this, [this] { createDisplay(); });
		});
	}

	~PulseMotionCanvas() override {
		display = nullptr;
		if (showing && state.source) obs_source_dec_showing(state.source);
	}

	void setMotionState(QString container, qint64 selected, QSet<qint64> controlled, bool punch,
		const QPointF &focus, double zoom, obs_source_t *draft = nullptr)
	{
		std::lock_guard lock(stateMutex);
		state.container = container.toUtf8();
		OBSSourceAutoRelease live = draft ? nullptr : obs_get_source_by_name(state.container.constData());
		if (!live && !draft && !state.container.isEmpty()) {
			OBSCanvasAutoRelease portrait = obs_get_canvas_by_name("Pulse Weaver Vertical");
			if (portrait) live = obs_canvas_get_source_by_name(portrait, state.container.constData());
		}
		OBSSource next = draft ? OBSSource(draft) : OBSSource(live);
		if (next != state.source) {
			if (showing && state.source) obs_source_dec_showing(state.source);
			state.source = next;
			showing = isVisible() && bool(state.source);
			if (showing) obs_source_inc_showing(state.source);
		}
		state.selected = selected;
		state.controlled = std::move(controlled);
		state.punch = punch;
		state.focus = focus;
		state.zoom = std::clamp(zoom, 1.0, 4.0);
	}

	Interaction interacted;
	std::function<void()> activated;
	std::function<void()> beginEdit;
	std::function<void(qint64, QPointF, double, double, int, bool)> transformed;

protected:
	void showEvent(QShowEvent *event) override
	{
		QWidget::showEvent(event);
		std::lock_guard lock(stateMutex);
		if (!showing && state.source) { obs_source_inc_showing(state.source); showing = true; }
	}
	void hideEvent(QHideEvent *event) override
	{
		QWidget::hideEvent(event);
		std::lock_guard lock(stateMutex);
		if (showing && state.source) obs_source_dec_showing(state.source);
		showing = false;
	}
	QPaintEngine *paintEngine() const override { return nullptr; }

	void paintEvent(QPaintEvent *event) override
	{
		createDisplay();
		QWidget::paintEvent(event);
	}

	void resizeEvent(QResizeEvent *event) override
	{
		QWidget::resizeEvent(event);
		createDisplay();
		if (display) {
			const QSize pixels = pixelSize();
			obs_display_resize(display, uint32_t(pixels.width()), uint32_t(pixels.height()));
		}
	}

	void mousePressEvent(QMouseEvent *event) override
	{
		if (event->button() != Qt::LeftButton) return;
		if (activated) activated();
		const State snapshot = snapshotState();
		const QSize canvas = sourceSize(snapshot.source);
		const QRectF surface = canvasRect(canvas);
		if (!surface.contains(event->position())) return;
		const QPointF point((event->position().x() - surface.left()) * canvas.width() / surface.width(),
			(event->position().y() - surface.top()) * canvas.height() / surface.height());
		auto *scene = sceneFor(snapshot.source);
		auto *selected = scene && snapshot.selected >= 0 ? obs_scene_find_sceneitem_by_id(scene, snapshot.selected) : nullptr;
		const int handle = !snapshot.punch && selected && obs_sceneitem_visible(selected) && !obs_sceneitem_locked(selected) ?
			cornerAt(selected, point, 12.0 * canvas.width() / surface.width()) : -1;
		if (handle >= 0) {
			const QPolygonF corners = motionItemPolygon(selected);
			dragItem = snapshot.selected;
			resizeCorner = handle;
			resizeCornerStart = corners.at(handle);
			resizePressPoint = point;
			resizeAnchor = corners.at((handle + 2) % 4);
			resizePolygon = corners;
			resizeAppliedX = resizeAppliedY = 1.0;
			resizeCrop = event->modifiers().testFlag(Qt::AltModifier);
			resizeFree = event->modifiers().testFlag(Qt::ShiftModifier) || resizeCrop;
			draggingResize = true;
			dragEditStarted = false;
			grabMouse();
			event->accept();
			return;
		}
		const qint64 itemId = topItemAt(snapshot.source, point);
		if (itemId < 0) return;
		const QPointF focus = itemPoint(snapshot.source, itemId, point);
		draggingFocus = snapshot.punch;
		draggingLayout = !snapshot.punch;
		dragEditStarted = false;
		lastDrag = point;
		dragItem = itemId;
		grabMouse();
		if (interacted) interacted(itemId, focus, !snapshot.punch);
	}

	void mouseMoveEvent(QMouseEvent *event) override
	{
		const State snapshot = snapshotState();
		const QSize canvas = sourceSize(snapshot.source);
		const QRectF surface = canvasRect(canvas);
		if (surface.isEmpty()) return;
		const QPointF point((event->position().x() - surface.left()) * canvas.width() / surface.width(),
			(event->position().y() - surface.top()) * canvas.height() / surface.height());
		if (!draggingResize && !draggingFocus && !draggingLayout) {
			auto *scene = sceneFor(snapshot.source);
			auto *selected = scene && snapshot.selected >= 0 ? obs_scene_find_sceneitem_by_id(scene, snapshot.selected) : nullptr;
			const int handle = !snapshot.punch && selected && obs_sceneitem_visible(selected) && !obs_sceneitem_locked(selected) ?
				cornerAt(selected, point, 12.0 * canvas.width() / surface.width()) : -1;
			setCursor(handle >= 0 ? (handle % 2 == 0 ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor) :
				selected && motionItemContains(selected, point) ? Qt::SizeAllCursor : Qt::CrossCursor);
			return;
		}
		if (dragItem < 0) return;
		if (draggingResize) {
			const double dragThreshold = 5.0 * canvas.width() / surface.width();
			if (!dragEditStarted && (point - resizePressPoint).manhattanLength() < dragThreshold) return;
			const QPointF adjustedPoint = point + resizeCornerStart - resizePressPoint;
			const QPointF diagonal = resizeCornerStart - resizeAnchor;
			const double lengthSquared = QPointF::dotProduct(diagonal, diagonal);
			if (lengthSquared < 1.0) return;
			double desiredX = std::clamp(QPointF::dotProduct(adjustedPoint - resizeAnchor, diagonal) / lengthSquared, 0.05, 20.0);
			double desiredY = desiredX;
			if (resizeFree && resizePolygon.size() == 4) {
				const QPointF horizontal = resizePolygon.at(1) - resizePolygon.at(0);
				const QPointF vertical = resizePolygon.at(3) - resizePolygon.at(0);
				const double determinant = horizontal.x() * vertical.y() - horizontal.y() * vertical.x();
				if (std::abs(determinant) > 1.0) {
					const QPointF offset = adjustedPoint - resizeAnchor;
					desiredX = std::clamp(std::abs((offset.x() * vertical.y() - offset.y() * vertical.x()) / determinant), 0.05, 20.0);
					desiredY = std::clamp(std::abs((horizontal.x() * offset.y() - horizontal.y() * offset.x()) / determinant), 0.05, 20.0);
				}
			}
			if (std::abs(desiredX - resizeAppliedX) < 0.0001 && std::abs(desiredY - resizeAppliedY) < 0.0001) return;
			if (!dragEditStarted && beginEdit) { beginEdit(); dragEditStarted = true; }
			if (transformed) transformed(dragItem, {}, desiredX / resizeAppliedX, desiredY / resizeAppliedY,
				(resizeCorner + 2) % 4, resizeCrop);
			resizeAppliedX = desiredX; resizeAppliedY = desiredY;
			return;
		}
		if (draggingLayout) {
			const double dragThreshold = dragEditStarted ? 0.5 : 5.0 * canvas.width() / surface.width();
			if ((point - lastDrag).manhattanLength() < dragThreshold) return;
			if (!dragEditStarted && beginEdit) { beginEdit(); dragEditStarted = true; }
			if (transformed) transformed(dragItem, point - lastDrag, 1.0, 1.0, -1, false);
			lastDrag = point;
		} else if (interacted) interacted(dragItem, itemPoint(snapshot.source, dragItem, point), false);
	}

	void mouseReleaseEvent(QMouseEvent *event) override
	{
		if (event->button() != Qt::LeftButton) return;
		draggingFocus = false;
		draggingLayout = false;
		draggingResize = false;
		resizeCorner = -1;
		dragItem = -1;
		if (mouseGrabber() == this) releaseMouse();
	}

	void wheelEvent(QWheelEvent *event) override
	{
		const State snapshot = snapshotState();
		if (snapshot.punch || snapshot.selected < 0) return;
		if (beginEdit) beginEdit();
		const double factor = event->angleDelta().y() > 0 ? 1.05 : 1.0 / 1.05;
		if (transformed) transformed(snapshot.selected, {}, factor, factor, -1, false);
		event->accept();
	}

private:
	struct State {
		QByteArray container;
		OBSSource source;
		qint64 selected = -1;
		QSet<qint64> controlled;
		bool punch = true;
		QPointF focus{0.5, 0.42};
		double zoom = 1.5;
	};
	mutable std::mutex stateMutex;
	State state;
	OBSDisplay display;
	bool showing = false;
	bool draggingFocus = false;
	bool draggingLayout = false;
	bool draggingResize = false;
	bool dragEditStarted = false;
	QPointF lastDrag;
	qint64 dragItem = -1;
	int resizeCorner = -1;
	QPointF resizeCornerStart;
	QPointF resizePressPoint;
	QPointF resizeAnchor;
	QPolygonF resizePolygon;
	double resizeAppliedX = 1.0;
	double resizeAppliedY = 1.0;
	bool resizeCrop = false;
	bool resizeFree = false;

	static int cornerAt(obs_sceneitem_t *item, const QPointF &point, double radius)
	{
		const QPolygonF corners = motionItemPolygon(item);
		for (int index = 0; index < corners.size(); ++index) {
			const QPointF distance = point - corners.at(index);
			if (QPointF::dotProduct(distance, distance) <= radius * radius) return index;
		}
		return -1;
	}

	State snapshotState() const
	{
		std::lock_guard lock(stateMutex);
		return state;
	}

	QSize pixelSize() const
	{
		const qreal scale = devicePixelRatioF();
		return QSize(std::max(1, qRound(width() * scale)), std::max(1, qRound(height() * scale)));
	}

	static QSize sourceSize(obs_source_t *source)
	{
		int width = source ? int(obs_source_get_width(source)) : 0;
		int height = source ? int(obs_source_get_height(source)) : 0;
		if (width <= 0 || height <= 0) {
			obs_video_info info{};
			if (obs_get_video_info(&info)) {
				width = int(info.base_width);
				height = int(info.base_height);
			}
		}
		return {std::max(1, width), std::max(1, height)};
	}

	QRectF canvasRect(const QSize &canvas) const
	{
		if (canvas.isEmpty()) return {};
		const QRectF available(contentsRect());
		const qreal scale = std::min(available.width() / canvas.width(), available.height() / canvas.height());
		const QSizeF fitted(canvas.width() * scale, canvas.height() * scale);
		return QRectF(QPointF((available.width() - fitted.width()) / 2.0,
			(available.height() - fitted.height()) / 2.0), fitted);
	}

	static obs_scene_t *sceneFor(obs_source_t *source)
	{
		obs_scene_t *scene = source ? obs_scene_from_source(source) : nullptr;
		return !scene && source ? obs_group_from_source(source) : scene;
	}

	static qint64 topItemAt(obs_source_t *source, const QPointF &point)
	{
		obs_scene_t *scene = sceneFor(source);
		if (!scene) return -1;
		struct Hits { QPointF point; qint64 id = -1; double area = std::numeric_limits<double>::infinity(); } hits{point};
		obs_scene_enum_items(scene, [](obs_scene_t *, obs_sceneitem_t *item, void *opaque) {
			auto &hits = *static_cast<Hits *>(opaque);
			if (obs_sceneitem_locked(item) || !motionItemContains(item, hits.point)) return true;
			const QRectF bounds = motionItemPolygon(item).boundingRect();
			const double area = std::max(1.0, bounds.width() * bounds.height());
			// Full-canvas chat and event overlays often have transparent pixels.
			// Prefer the smaller visible item underneath so inset cameras can be selected by clicking them.
			if (area <= hits.area) { hits.id = obs_sceneitem_get_id(item); hits.area = area; }
			return true;
		}, &hits);
		return hits.id;
	}

	static QPointF itemPoint(obs_source_t *source, qint64 itemId, const QPointF &point)
	{
		obs_scene_t *scene = sceneFor(source);
		obs_sceneitem_t *item = scene ? obs_scene_find_sceneitem_by_id(scene, itemId) : nullptr;
		return motionItemPoint(item, point);
	}

	void createDisplay()
	{
		if (display || !windowHandle() || !windowHandle()->isExposed()) return;
		const QSize pixels = pixelSize();
		gs_init_data info{};
		info.cx = uint32_t(pixels.width());
		info.cy = uint32_t(pixels.height());
		info.format = GS_BGRA;
		info.zsformat = GS_ZS_NONE;
#ifdef _WIN32
		info.window.hwnd = reinterpret_cast<HWND>(windowHandle()->winId());
#else
		return;
#endif
		display = obs_display_create(&info, 0xFF0B0712);
		if (display) obs_display_add_draw_callback(display, &PulseMotionCanvas::render, this);
	}

	static void render(void *opaque, uint32_t displayWidth, uint32_t displayHeight)
	{
		auto *canvas = static_cast<PulseMotionCanvas *>(opaque);
		const State snapshot = canvas->snapshotState();
		OBSSource source = snapshot.source;
		vec4 clearColor;
		vec4_set(&clearColor, 0.015f, 0.01f, 0.03f, 1.0f);
		gs_clear(GS_CLEAR_COLOR, &clearColor, 0.0f, 0);
		if (!source || !displayWidth || !displayHeight) return;
		const QSize sourcePixels = sourceSize(snapshot.source);
		const uint32_t canvasWidth = uint32_t(sourcePixels.width());
		const uint32_t canvasHeight = uint32_t(sourcePixels.height());
		const float scale = std::min(float(displayWidth) / canvasWidth, float(displayHeight) / canvasHeight);
		const int fittedWidth = int(canvasWidth * scale);
		const int fittedHeight = int(canvasHeight * scale);
		const int left = (int(displayWidth) - fittedWidth) / 2;
		const int top = (int(displayHeight) - fittedHeight) / 2;
		gs_viewport_push();
		gs_projection_push();
		gs_ortho(0.0f, float(canvasWidth), 0.0f, float(canvasHeight), -100.0f, 100.0f);
		gs_set_viewport(left, top, fittedWidth, fittedHeight);
		motionDrawSolid(0, 0, float(canvasWidth), float(canvasHeight), 0xFF000000);
		obs_source_video_render(source);
		obs_scene_t *scene = sceneFor(source);
		if (scene) {
			obs_sceneitem_t *selected = snapshot.selected >= 0 ?
				obs_scene_find_sceneitem_by_id(scene, snapshot.selected) : nullptr;
			if (selected) {
				const QPolygonF corners = motionItemPolygon(selected);
				motionDrawLines(corners, 0xFFFF4BD8);
				if (!snapshot.punch && obs_sceneitem_visible(selected) && !obs_sceneitem_locked(selected)) {
					const float outer = 7.0f / scale;
					const float inner = 4.0f / scale;
					for (const QPointF &corner : corners) {
						motionDrawSolid(float(corner.x()) - outer, float(corner.y()) - outer,
							float(corner.x()) + outer, float(corner.y()) + outer, 0xFF101827);
						motionDrawSolid(float(corner.x()) - inner, float(corner.y()) - inner,
							float(corner.x()) + inner, float(corner.y()) + inner, 0xFF5CFFFF);
					}
				}
				if (snapshot.punch) {
					const double regionWidth = 1.0 / snapshot.zoom;
					const double regionHeight = 1.0 / snapshot.zoom;
					const double regionLeft = std::clamp(snapshot.focus.x() - regionWidth / 2.0, 0.0, 1.0 - regionWidth);
					const double regionTop = std::clamp(snapshot.focus.y() - regionHeight / 2.0, 0.0, 1.0 - regionHeight);
					QPolygonF region;
					for (const QPointF &point : {QPointF(regionLeft, regionTop),
						QPointF(regionLeft + regionWidth, regionTop),
						QPointF(regionLeft + regionWidth, regionTop + regionHeight),
						QPointF(regionLeft, regionTop + regionHeight)})
						region << motionCanvasPoint(selected, point);
					motionDrawLines(region, 0xFF5CFFFF);
					const QPointF focus = motionCanvasPoint(selected, snapshot.focus);
					const float radius = std::max(8.0f, 12.0f / scale);
					motionDrawLines({focus + QPointF(-radius, 0), focus + QPointF(radius, 0),
						focus + QPointF(0, -radius), focus + QPointF(0, radius)}, 0xFFFFFFFF, false);
				}
			}
		}
		gs_reset_viewport();
		gs_projection_pop();
		gs_viewport_pop();
	}
};

PulseMotionEngine::PulseMotionEngine(QObject *parent, QString path, EventCallback callback)
	: QObject(parent), storagePath(std::move(path)), eventCallback(std::move(callback))
{
	load();
	syncHotkeys();
	animationTimer.setTimerType(Qt::PreciseTimer);
	animationTimer.setInterval(16);
	connect(&animationTimer, &QTimer::timeout, this, [this] { tick(); });
	stageTimer.setSingleShot(true);
	connect(&stageTimer, &QTimer::timeout, this, [this] { beginAfterStage(); });
	obs_frontend_add_save_callback(saveAppliedLook, this);
	// The portrait Program may change without emitting a main-scene event.
	lookValidationTimer.setInterval(400);
	connect(&lookValidationTimer, &QTimer::timeout, this, [this] { validateAppliedLook(); });
	if (auto *selector = stageSelector()) {
		connect(selector, &QComboBox::currentIndexChanged, this, [this](int index) {
			validateAppliedLook();
			if (index == expectedStageIndex) {
				expectedStageIndex = -1;
				return;
			}
			cancelForManualStageChange();
			populateStages();
		});
	}
}

PulseMotionEngine::~PulseMotionEngine()
{
	obs_frontend_remove_save_callback(saveAppliedLook, this);
	lookValidationTimer.stop();
	animationTimer.stop();
	stageTimer.stop();
	previewTimer.stop();
	delete editor;
	if (active && active->phase != "changing_stage") {
		applyTracks(active->tracks, &Track::baseline);
	}
	active.reset();
	for (quint64 id : std::as_const(hotkeys))
		obs_hotkey_unregister(obs_hotkey_id(id));
	hotkeys.clear();
	hotkeyActions.clear();
}

void PulseMotionEngine::load()
{
	QFile file(storagePath);
	if (!file.open(QIODevice::ReadOnly)) { if (file.exists()) originalStoreValid = false; return; }
	QJsonParseError error;
	const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
	if (error.error != QJsonParseError::NoError || !document.isObject()) { originalStoreValid = false; return; }
	const QJsonObject root = document.object();
	// An unknown schema or malformed authoritative array must never become an
	// apparently empty catalogue that the next editor action overwrites.
	if (root.value("version").toDouble(-1) != 1 || !root.value("actions").isArray() ||
		(root.contains("originals") && !root.value("originals").isArray()) ||
		(root.contains("originalScenes") && !root.value("originalScenes").isObject())) {
		originalStoreValid = false;
		return;
	}
	for (const QJsonValue &action : root.value("actions").toArray()) {
		if (!action.isObject()) { originalStoreValid = false; return; }
	}
	storageRoot = root;
	originals = root.value("originals").toArray();
	originalScenes = root.value("originalScenes").toObject();
	actions = root.value("actions").toArray();
}

bool PulseMotionEngine::save()
{
	if (!originalStoreValid) { setStatus("Motion storage could not be read. Recover the saved file before changing output.", true); return false; }
	QDir().mkpath(QFileInfo(storagePath).absolutePath());
	QSaveFile file(storagePath);
	if (!file.open(QIODevice::WriteOnly)) {
		setStatus("Could not save motion actions: " + file.errorString(), true);
		return false;
	}
	QJsonObject next = storageRoot;
	next.insert("version", 1);
	next.insert("actions", actions);
	next.insert("originals", originals);
	next.insert("originalScenes", originalScenes);
	const QByteArray data = QJsonDocument(next).toJson(QJsonDocument::Indented);
	if (file.write(data) != data.size()) { file.cancelWriting(); setStatus("Motion storage write failed.", true); return false; }
	if (!file.commit()) {
		setStatus("Could not finish saving motion actions.", true);
		return false;
	}
	storageRoot = next;
	syncHotkeys();
	validateAppliedLook();
	return true;
}

void PulseMotionEngine::syncHotkeys()
{
	QSet<QString> wanted;
	for (const QJsonValue &value : actions) {
		const QJsonObject action = value.toObject();
		const QString id = action.value("id").toString();
		if (!id.isEmpty() && !action.value("draft").toBool()) wanted.insert(id);
	}
	for (auto iterator = hotkeys.begin(); iterator != hotkeys.end();) {
		if (wanted.contains(iterator.key())) {
			++iterator;
			continue;
		}
		obs_hotkey_unregister(obs_hotkey_id(iterator.value()));
		hotkeyActions.remove(iterator.value());
		iterator = hotkeys.erase(iterator);
	}
	for (const QJsonValue &value : actions) {
		const QJsonObject action = value.toObject();
		const QString actionId = action.value("id").toString();
		if (!wanted.contains(actionId) || hotkeys.contains(actionId)) continue;
		const QByteArray key = ("PulseWeaver.Motion." + actionId).toUtf8();
		const QByteArray description = ("Pulse Weaver Motion: " + action.value("name").toString()).toUtf8();
		const obs_hotkey_id registered = obs_hotkey_register_frontend(key.constData(), description.constData(),
			&PulseMotionEngine::hotkeyTriggered, this);
		if (registered == OBS_INVALID_HOTKEY_ID) continue;
		hotkeys.insert(actionId, quint64(registered));
		hotkeyActions.insert(quint64(registered), actionId);
	}
}

void PulseMotionEngine::hotkeyTriggered(void *data, obs_hotkey_id id, obs_hotkey_t *, bool pressed)
{
	if (!pressed || !data) return;
	auto *engine = static_cast<PulseMotionEngine *>(data);
	const QString actionId = engine->hotkeyActions.value(quint64(id));
	if (actionId.isEmpty()) return;
	QPointer<PulseMotionEngine> guarded(engine);
	QMetaObject::invokeMethod(engine, [guarded, actionId] {
		if (guarded) guarded->runAction(actionId);
	}, Qt::QueuedConnection);
}

QWidget *PulseMotionEngine::createEditor(QWidget *parent)
{
	if (editor)
		return editor;
	editor = new QWidget(parent);
	auto *root = new QVBoxLayout(editor);
	root->setContentsMargins(0, 0, 0, 0);
	root->setSpacing(4);

	auto *intro = new QLabel("Pick a stage → choose a look → arrange either canvas. Save once, trigger from Lumia.");
	intro->setWordWrap(true);
	intro->setObjectName("Kicker");
	root->addWidget(intro);
	intro->hide();

	auto *splitter = new QSplitter(Qt::Vertical);
	splitter->setChildrenCollapsible(false);
	splitter->setHandleWidth(0);
	root->addWidget(splitter, 1);
	auto *libraryPage = new QFrame;
	libraryPage->setMaximumHeight(104);
	auto *libraryLayout = new QVBoxLayout(libraryPage);
	libraryLayout->setContentsMargins(4, 2, 4, 2);
	libraryLayout->setSpacing(2);
	auto *stageRow = new QHBoxLayout;
	stageRow->setSpacing(8);
	libraryLayout->addLayout(stageRow);
	actionList = new QListWidget;
	actionList->hide();
	stagePicker = new QComboBox(libraryPage);
	stagePicker->setToolTip("Search stages when the strip is full");
	stagePicker->setAccessibleName("Find a stage to design");
	stagePicker->setEditable(true);
	stagePicker->setInsertPolicy(QComboBox::NoInsert);
	stagePicker->setMaximumWidth(190);
	stagePicker->hide();
	lookPicker = new QComboBox(libraryPage);
	lookPicker->setToolTip("Choose a look within this stage");
	lookPicker->hide();
	auto makeNavigationStrip = [libraryPage](QPointer<QWidget> &cards) {
		auto *scroll = new QScrollArea(libraryPage);
		scroll->setWidgetResizable(true);
		scroll->setFrameShape(QFrame::NoFrame);
		scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
		scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
		scroll->setFixedHeight(44);
		cards = new QWidget(scroll);
		auto *row = new QHBoxLayout(cards);
		row->setContentsMargins(2, 0, 2, 0);
		row->setSpacing(10);
		scroll->setWidget(cards);
		return scroll;
	};
	stageRow->addWidget(new QLabel("Stage", libraryPage));
	stageRow->addWidget(makeNavigationStrip(stageCards), 1);
	stageRow->addWidget(stagePicker);
	auto *commandRow = new QHBoxLayout;
	commandRow->setSpacing(6);
	stageRow->addLayout(commandRow);
	auto *lookRow = new QHBoxLayout;
	lookRow->setSpacing(8);
	auto *lookLabel = new QLabel("Look · select to edit", libraryPage);
	lookLabel->setToolTip("Selecting a Look opens its saved layout on the design canvases. Changes stay off air until you run the saved Look live.");
	lookRow->addWidget(lookLabel);
	lookRow->addWidget(makeNavigationStrip(lookCards), 1);
	auto *editLook = new QPushButton("Edit selected look", libraryPage);
	editLook->setToolTip("Select a Look, then choose a layer or click a canvas to change its layout. Save look when finished.");
	lookRow->addWidget(editLook);
	auto *newLayout = new QPushButton("+ New look", libraryPage);
	newLayout->setToolTip("Create a new Look in this Stage with its own source positions and visibility.");
	lookRow->addWidget(newLayout);
	auto *duplicateLook = new QPushButton("Duplicate look", libraryPage);
	duplicateLook->setToolTip("Copy the selected Look as a starting point for a new one.");
	lookRow->addWidget(duplicateLook);
	libraryLayout->addLayout(lookRow);
	auto *showBuilder = new QPushButton("Build my show…");
	showBuilder->setObjectName("Primary");
	showBuilder->setProperty("motionShowBuilder", true);
	showBuilder->setToolTip("Choose your sources and layouts, then create a complete show.");
	commandRow->addWidget(showBuilder);
	connect(showBuilder, &QPushButton::clicked, this, [this] { openShowWizard(); });
	auto *newPunch = new QPushButton("+ CLOSE-UP");
	commandRow->addWidget(newPunch);
	newPunch->hide();
	auto *originalButton = new QPushButton("RESTORE ORIGINAL SCENES");
	originalButton->setToolTip("Restore protected original framing, visibility and layers, even after restarting.");
	commandRow->addWidget(originalButton);
	originalButton->hide();
	auto *moreButton = new QToolButton(libraryPage);
	moreButton->setText("•••");
	moreButton->setToolTip("Stage and look tools");
	moreButton->setPopupMode(QToolButton::InstantPopup);
	auto *moreMenu = new QMenu(moreButton);
	connect(moreMenu->addAction("New look…"), &QAction::triggered, newLayout, &QPushButton::click);
	connect(moreMenu->addAction("New camera close-up"), &QAction::triggered, newPunch, &QPushButton::click);
	moreMenu->addSeparator();
	connect(moreMenu->addAction("Restore original scenes"), &QAction::triggered, originalButton, &QPushButton::click);
	auto *quickStartAction = moreMenu->addAction("Quick start · four looks");
	auto *importAction = moreMenu->addAction("Import Move / Lumia JSON…");
	connect(quickStartAction, &QAction::triggered, this, [this] { createStarterStage(); });
	connect(importAction, &QAction::triggered, this, [this] { importFromFile(); });
	moreButton->setMenu(moreMenu);
	commandRow->addWidget(moreButton);
	connect(originalButton, &QPushButton::clicked, this, [this] {
		const QJsonObject result = restoreOriginals();
		setStatus(result.value("message").toString(), !result.value("ok").toBool());
	});

	splitter->addWidget(libraryPage);

	auto *details = new QWidget;
	auto *detailsLayout = new QVBoxLayout(details);
	detailsLayout->setContentsMargins(0, 0, 0, 0);
	auto *workspace = new QSplitter;
	workspace->setChildrenCollapsible(false);
	detailsLayout->addWidget(workspace, 1);
	auto *inspector = new QScrollArea;
	advancedPanel = inspector;
	inspector->setWidgetResizable(true);
	inspector->setFrameShape(QFrame::NoFrame);
	inspector->setMinimumWidth(290);
	inspector->setMaximumWidth(390);
	auto *inspectorBody = new QWidget;
	auto *inspectorLayout = new QVBoxLayout(inspectorBody);
	inspectorLayout->setContentsMargins(4, 4, 4, 4);
	inspectorLayout->setSpacing(8);
	inspector->setWidget(inspectorBody);
	auto inspectorPage = [inspectorLayout](const QString &title) {
		auto *page = new QGroupBox(title);
		auto *form = new QFormLayout(page);
		form->setRowWrapPolicy(QFormLayout::WrapAllRows);
		form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		form->setContentsMargins(8, 12, 8, 8);
		form->setSpacing(7);
		inspectorLayout->addWidget(page);
		return form;
	};
	auto *form = inspectorPage("Look details");
	auto *timingForm = inspectorPage("Movement");
	auto *stageForm = inspectorPage("Trigger behaviour");
	inspectorLayout->addStretch();
	nameField = new QLineEdit;
	nameField->setPlaceholderText("For example: Camera close-up");
	kindField = new QComboBox;
	kindField->addItem("Zoom inside a camera frame", "punch");
	kindField->addItem("Animated stage look", "layout");
	policyField = new QComboBox;
	policyField->addItem("Switch to this Stage, then run", "switch");
	policyField->addItem("Only run when this Stage is showing", "only");
	policyField->addItem("Use the current Stage", "current");
	stageField = new QComboBox;
	sceneField = new QComboBox;
	sourceField = new QComboBox;
	zoomField = new QSpinBox;
	zoomField->setRange(100, 400);
	zoomField->setValue(150);
	zoomField->setSuffix(" %");
	durationField = new QSpinBox;
	durationField->setRange(0, 15000);
	durationField->setValue(PulseShow::DefaultMovementDurationMs);
	durationField->setSuffix(" ms");
	holdField = new QSpinBox;
	holdField->setRange(0, 60000);
	holdField->setValue(5000);
	holdField->setSuffix(" ms");
	restoreField = new QCheckBox("Restore the original framing when finished");
	restoreField->setChecked(true);
	returnStageField = new QCheckBox("Return to the previous Stage afterwards");
	policyField->setVisible(false);
	auto *policyCards = new QWidget;
	auto *policyLayout = new QVBoxLayout(policyCards);
	policyLayout->setContentsMargins(0, 0, 0, 0);
	policyLayout->setSpacing(6);
	auto *policyGroup = new QButtonGroup(policyCards);
	policyGroup->setExclusive(true);
	for (const auto &[label, value] : std::initializer_list<std::pair<QString, QString>>{
			{"GO TO STAGE\nthen move", "switch"}, {"STAGE ONLY\notherwise stop", "only"},
			{"CURRENT STAGE\nmove here", "current"}}) {
		auto *choice = new QToolButton;
		choice->setObjectName("PulseWeaverMotionPolicyChoice");
		choice->setText(label);
		choice->setCheckable(true);
		choice->setProperty("motionPolicy", value);
		choice->setToolButtonStyle(Qt::ToolButtonTextOnly);
		choice->setMinimumHeight(54);
		choice->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
		choice->setChecked(value == "switch");
		policyGroup->addButton(choice);
		policyLayout->addWidget(choice);
		connect(choice, &QToolButton::clicked, this, [this, value] {
			const int row = policyField ? policyField->findData(value) : -1;
			if (row >= 0) policyField->setCurrentIndex(row);
		});
	}
	connect(policyField, &QComboBox::currentIndexChanged, policyCards, [this, policyGroup] {
		for (QAbstractButton *button : policyGroup->buttons())
			button->setChecked(button->property("motionPolicy").toString() == policyField->currentData().toString());
	});

	auto visualRange = [](QSpinBox *spin) {
		auto *host = new QWidget;
		auto *layout = new QHBoxLayout(host);
		layout->setContentsMargins(0, 0, 0, 0);
		auto *slider = new QSlider(Qt::Horizontal);
		slider->setRange(spin->minimum(), spin->maximum());
		slider->setValue(spin->value());
		layout->addWidget(slider, 1);
		layout->addWidget(spin);
		QObject::connect(slider, &QSlider::valueChanged, spin, &QSpinBox::setValue);
		QObject::connect(spin, &QSpinBox::valueChanged, slider, &QSlider::setValue);
		return host;
	};
	form->addRow("Look name", nameField);
	form->addRow("What should happen?", kindField);
	stageForm->addRow("When triggered", policyCards);
	stageForm->addRow("Assigned Stage", stageField);
	form->addRow("Scene or group", sceneField);
	form->addRow("Camera / source", sourceField);
	form->addRow("How close?", visualRange(zoomField));
	auto *presets = new QWidget;
	auto *presetRow = new QHBoxLayout(presets);
	presetRow->setContentsMargins(0, 0, 0, 0);
	for (int zoom : {125, 150, 200}) {
		auto *preset = new QPushButton(QString::number(zoom) + "%");
		presetRow->addWidget(preset);
		connect(preset, &QPushButton::clicked, zoomField, [this, zoom] { zoomField->setValue(zoom); });
	}
	form->addRow(presets);
	auto *centerFocus = new QPushButton("Centre focus");
	form->addRow(centerFocus);
	connect(centerFocus, &QPushButton::clicked, this, [this] {
		editorFocus = QPointF(0.5, 0.5);
		syncVisualCanvas();
	});
	timingForm->addRow("Move into position", visualRange(durationField));
	timingForm->addRow("Hold the close-up", visualRange(holdField));
	timingForm->addRow(restoreField);
	stageForm->addRow(returnStageField);

	auto *canvasCard = new QFrame;
	canvasCard->setObjectName("PulseWeaverCard");
	auto *canvasLayout = new QVBoxLayout(canvasCard);
	canvasLayout->setContentsMargins(12, 10, 12, 10);
	canvasLayout->setSpacing(8);
	auto *canvasHeading = new QLabel("DESIGN CANVAS  ·  EDIT WITHOUT CHANGING OUTPUT");
	canvasHeading->setObjectName("PulseWeaverCardTitle");
	canvasLayout->addWidget(canvasHeading);
	canvasHeading->hide();
	auto *canvasHelp = new QLabel("Choose a source, drag inside to move, or drag a corner handle to resize.");
	canvasHelp->setWordWrap(true);
	canvasHelp->setObjectName("Muted");
	canvasLayout->addWidget(canvasHelp);
	canvasHelp->hide();
	visualCanvas = new PulseMotionCanvas;
	visualCanvas->setMinimumSize(500, 280);
	visualCanvas->activated = [this] { activateDraft(mainContainer); };
	visualCanvas->interacted = [this](qint64 itemId, const QPointF &focus, bool toggle) {
		activateDraft(mainContainer);
		visualCanvasInteraction(itemId, focus, toggle);
	};
	auto *previewSurfaces = new QHBoxLayout;
	previewSurfaces->setSpacing(12);
	auto *portraitPanel = new QWidget(canvasCard);
	auto *portraitLayout = new QVBoxLayout(portraitPanel);
	portraitLayout->setContentsMargins(6, 0, 6, 6);
	portraitLayout->setSpacing(8);
	auto *portraitLabel = new QLabel("9:16 · Portrait · click to edit", portraitPanel);
	portraitLabel->setObjectName("MotionPortraitLabel");
	portraitLayout->addWidget(portraitLabel);
	portraitCanvas = new PulseMotionCanvas(portraitPanel);
	portraitCanvas->activated = [this] { activateDraft(pairedContainer); };
	portraitCanvas->setMinimumSize(170, 280);
	portraitCanvas->setToolTip("Drag to move · corner to resize · Shift + corner to stretch · Alt + corner to crop");
	portraitCanvas->setMaximumWidth(240);
	portraitCanvas->interacted = [this](qint64 itemId, const QPointF &focus, bool toggle) {
		activateDraft(pairedContainer);
		visualCanvasInteraction(itemId, focus, toggle);
	};
	portraitLayout->addWidget(portraitCanvas, 1);
	previewSurfaces->addWidget(portraitPanel, 1);
	auto *landscapePanel = new QWidget(canvasCard);
	auto *landscapeLayout = new QVBoxLayout(landscapePanel);
	landscapeLayout->setContentsMargins(6, 0, 6, 6);
	landscapeLayout->setSpacing(8);
	auto *landscapeLabel = new QLabel("16:9 · Landscape · click to edit", landscapePanel);
	landscapeLabel->setObjectName("MotionLandscapeLabel");
	landscapeLayout->addWidget(landscapeLabel);
	landscapeLayout->addWidget(visualCanvas, 1);
	visualCanvas->setToolTip("Drag to move · corner to resize · Shift + corner to stretch · Alt + corner to crop");
	previewSurfaces->addWidget(landscapePanel, 4);
	canvasLayout->addLayout(previewSurfaces, 1);
	auto *gestureHelp = new QLabel("Drag to move    ◇ Resize    Shift + ◇ Stretch    Alt + ◇ Crop", canvasCard);
	gestureHelp->setObjectName("Muted");
	auto *canvasShortcuts = new QHBoxLayout;
	canvasShortcuts->addWidget(gestureHelp, 1);
	auto *swapFocusButton = new QPushButton("Swap focus", canvasCard);
	swapFocusButton->setAccessibleName("Swap the large and supporting sources on both canvases");
	swapFocusButton->setToolTip("Swap the main and inset sources, keeping each source's own crop. Save the look when it is right.");
	auto *chooseLayoutButton = new QPushButton("Choose sources + layout…", canvasCard);
	chooseLayoutButton->setAccessibleName("Choose the main source, supporting source and layout for both canvases");
	chooseLayoutButton->setToolTip("Preview a main source and supporting source on both canvases. Undo or save the look afterwards.");
	canvasShortcuts->addWidget(chooseLayoutButton);
	canvasShortcuts->addWidget(swapFocusButton);
	canvasLayout->addLayout(canvasShortcuts);
	connect(chooseLayoutButton, &QPushButton::clicked, this, [this] { chooseQuickLayout(); });
	connect(swapFocusButton, &QPushButton::clicked, this, [this] { swapFocus(); });
	auto *layerRail = new QFrame;
	layerRail->setObjectName("PulseWeaverCard");
	layerRail->setMinimumWidth(218);
	layerRail->setMaximumWidth(262);
	auto *railLayout = new QVBoxLayout(layerRail);
	railLayout->setContentsMargins(8, 8, 8, 8);
	railLayout->setSpacing(7);
	auto *layersHeading = new QLabel("Layers", layerRail);
	layersHeading->setObjectName("PulseWeaverCardTitle");
	railLayout->addWidget(layersHeading);
	auto *layersHint = new QLabel("Choose a layer to edit or set its saved visibility.", layerRail);
	layersHint->setWordWrap(true);
	layersHint->setObjectName("Muted");
	railLayout->addWidget(layersHint);
	auto *sourceScroll = new QScrollArea;
	sourceScroll->setWidgetResizable(true);
	sourceScroll->setFrameShape(QFrame::NoFrame);
	sourceScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	sourceChips = new QWidget;
	sourceChips->setLayout(new QVBoxLayout);
	sourceChips->layout()->setContentsMargins(0, 0, 0, 0);
	sourceScroll->setWidget(sourceChips);
	railLayout->addWidget(sourceScroll, 1);
	lookTools = new QWidget;
	auto *toolRows = new QVBoxLayout(lookTools);
	toolRows->setContentsMargins(0, 0, 0, 0);
	toolRows->setSpacing(5);
	auto *addSource = new QPushButton("+ Source");
	addSource->setToolTip("Add an existing source to this look");
	railLayout->addWidget(addSource);
	connect(addSource, &QPushButton::clicked, this, [this] { addDraftSource(); });
	selectedSourceLabel = new QLabel("", lookTools);
	selectedSourceLabel->setObjectName("PulseWeaverCardTitle");
	selectedSourceLabel->setWordWrap(true);
	toolRows->addWidget(selectedSourceLabel);
	auto *placeLabel = new QLabel("Place selected source", lookTools);
	placeLabel->setStyleSheet("color:#92b8d0;font-size:11px;font-weight:700;");
	toolRows->addWidget(placeLabel);
	auto *quickPlaces = new QGridLayout;
	quickPlaces->setSpacing(5);
	for (const auto &[label, operation] : std::vector<std::pair<QString, QString>>{
		{"Fill", "cover"}, {"Corner", "corner"}, {"Left", "left"}, {"Right", "right"}}) {
		auto *button = new QToolButton(lookTools);
		button->setText(label);
		button->setAccessibleName("Place source: " + label);
		button->setToolTip(operation == "cover" ? "Fill the canvas, cropping the image edges if needed" :
			operation == "corner" ? "Place a smaller view in the corner" :
			operation == "left" ? "Place the source in the left half" : "Place the source in the right half");
		button->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
		button->setMinimumHeight(67);
		button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
		const qreal ratio = button->devicePixelRatioF();
		QPixmap diagram(qRound(70 * ratio), qRound(38 * ratio));
		diagram.setDevicePixelRatio(ratio);
		diagram.fill(QColor(10, 17, 28));
		QPainter painter(&diagram);
		painter.setPen(QPen(QColor(80, 168, 207), 2));
		painter.drawRoundedRect(QRect(3, 3, 64, 32), 4, 4);
		QRect focus = operation == "corner" ? QRect(45, 6, 19, 12) :
			operation == "left" ? QRect(6, 6, 29, 26) :
			operation == "right" ? QRect(35, 6, 29, 26) : QRect(6, 6, 58, 26);
		painter.fillRect(focus, QColor(64, 185, 225));
		painter.end();
		button->setIcon(QIcon(diagram));
		button->setIconSize(QSize(70, 38));
		button->setObjectName("PulseWeaverMotionPlacement");
		const int index = quickPlaces->count();
		quickPlaces->addWidget(button, index / 2, index % 2);
		connect(button, &QToolButton::clicked, this, [this, operation] { editDraft(operation); });
	}
	toolRows->addLayout(quickPlaces);
	auto *placementRow = new QHBoxLayout;
	auto *arrange = new QToolButton;
	arrange->setText("More placement ▾");
	arrange->setPopupMode(QToolButton::InstantPopup);
	auto *arrangeMenu = new QMenu(arrange);
	for (const auto &[label, operation] : std::vector<std::pair<QString, QString>>{
		{"Fit on canvas", "fill"},
		{"Full-canvas overlay · lock framing", "overlay"}}) {
		connect(arrangeMenu->addAction(label), &QAction::triggered, this, [this, operation] { editDraft(operation); });
	}
	arrange->setMenu(arrangeMenu);
	arrangeMenu->addSeparator();
	connect(arrangeMenu->addAction("Adapt landscape to portrait"), &QAction::triggered, this, [this] { adaptPortrait(); });
	connect(arrangeMenu->addAction("Keep this overlay full canvas in every look"), &QAction::triggered, this, [this] { pinOverlayAcrossLooks(); });
	placementRow->addWidget(arrange);
	auto *layerMenuButton = new QToolButton;
	layerMenuButton->setText("Layer ▾");
	layerMenuButton->setPopupMode(QToolButton::InstantPopup);
	auto *layerMenu = new QMenu(layerMenuButton);
	for (const auto &[label, operation] : std::vector<std::pair<QString, QString>>{
		{"Bring to front", "front"}, {"Send to back", "back"}, {"Lock or unlock", "lock"}})
		connect(layerMenu->addAction(label), &QAction::triggered, this, [this, operation] { editDraft(operation); });
	layerMenuButton->setMenu(layerMenu);
	placementRow->addWidget(layerMenuButton);
	toolRows->addLayout(placementRow);
	auto *historyRow = new QHBoxLayout;
	for (const auto &[label, operation] : std::vector<std::pair<QString, QString>>{{"↶ Undo", "undo"}, {"↷ Redo", "redo"}}) {
		auto *button = new QToolButton;
		button->setText(label);
		historyRow->addWidget(button);
		connect(button, &QToolButton::clicked, this, [this, operation] { editDraft(operation); });
	}
	toolRows->addLayout(historyRow);
	railLayout->addWidget(lookTools);
	auto *previewTools = new QWidget(canvasCard);
	auto *previewToolsLayout = new QVBoxLayout(previewTools);
	previewToolsLayout->setContentsMargins(0, 0, 0, 0);
	previewToolsLayout->setSpacing(5);
	previewExplanation = new QLabel(previewTools);
	previewExplanation->setObjectName("Muted");
	previewExplanation->setWordWrap(true);
	previewToolsLayout->addWidget(previewExplanation);
	auto *previewStartRow = new QHBoxLayout;
	previewStartRow->addWidget(new QLabel("Preview from", previewTools));
	previewFromLook = new QComboBox(previewTools);
	previewFromLook->setAccessibleName("Starting look for offline movement preview");
	previewFromLook->setToolTip("Choose another saved look in this Stage, or use the scene's current placement. This never changes the live output.");
	previewStartRow->addWidget(previewFromLook, 1);
	previewToolsLayout->addLayout(previewStartRow);
	auto *previewRow = new QHBoxLayout;
	auto *previewButton = new QPushButton("▶ Play look movement");
	previewProgress = new QSlider(Qt::Horizontal);
	previewProgress->setRange(0, 100); previewProgress->setValue(100);
	previewProgress->setToolTip("Scrub from the chosen starting look to this look. Only the design canvases change.");
	previewRow->addWidget(previewButton); previewRow->addWidget(previewProgress, 1);
	previewToolsLayout->addLayout(previewRow);
	previewFeedback = new QLabel("This preview changes the design canvases only.", previewTools);
	previewFeedback->setObjectName("Muted");
	previewFeedback->setWordWrap(true);
	previewToolsLayout->addWidget(previewFeedback);
	canvasLayout->addWidget(previewTools);
	previewTools->setVisible(kindField->currentData().toString() == "layout");
	connect(kindField, &QComboBox::currentIndexChanged, previewTools, [this, previewTools] {
		previewTools->setVisible(kindField->currentData().toString() == "layout");
	});
	connect(previewProgress, &QSlider::valueChanged, this, [this](int value) { previewDraft(value); });
	connect(previewFromLook, &QComboBox::currentIndexChanged, this, [this](int) {
		previewTimer.stop(); previewScene = nullptr; pairedPreviews.clear();
		if (previewProgress) previewProgress->setValue(100);
		if (previewFeedback) previewFeedback->setText("Starting placement changed. Press Play to rehearse the movement.");
		syncVisualCanvas();
	});
	connect(previewButton, &QPushButton::clicked, this, [this] {
		if (!draftScene || kindField->currentData().toString() != "layout") {
			setStatus("Choose a saved stage look before previewing its movement.", true); return;
		}
		auto differs = [this](const QString &container, qint64 originalId, OBSSceneItem target) {
			if (!target) return false;
			obs_source_t *source = obs_sceneitem_get_source(target);
			OBSSceneItem live = resolveItem(container, originalId,
				QString::fromUtf8(obs_source_get_name(source)), false,
				QString::fromUtf8(obs_source_get_uuid(source)));
			if (!live) return false;
			Transform from = capture(live);
			previewStartTransform(container, target, originalId, from);
			const Transform to = capture(target);
			if (!from.visible && !to.visible) return false;
			QJsonObject before = serialize(from), after = serialize(to);
			before.remove("locked"); after.remove("locked");
			return before != after;
		};
		bool changes = false;
		for (int row = 0; itemTree && row < itemTree->topLevelItemCount() && !changes; ++row) {
			const auto *entry = itemTree->topLevelItem(row);
			if (entry->checkState(0) != Qt::Checked) continue;
			const qint64 id = entry->data(0, Qt::UserRole).toString().toLongLong();
			changes = differs(draftContainer, id, draftItem(id));
		}
		for (auto canvas = parkedDrafts.cbegin(); canvas != parkedDrafts.cend() && !changes; ++canvas)
			for (auto item = canvas->ids.cbegin(); item != canvas->ids.cend() && !changes; ++item)
				if (canvas->controlled.contains(item.key()))
					changes = differs(canvas.key(), item.key(), obs_scene_find_sceneitem_by_id(canvas->scene, item.value()));
		if (!changes) {
			if (previewFeedback) previewFeedback->setText("No movement: the starting placement already matches this Look. Choose another starting Look.");
			setStatus("The chosen starting placement already matches this Look. Choose a different starting Look above to see movement.");
			return;
		}
		const QString fromName = previewFromLook && !previewFromLook->currentData().toString().isEmpty() ?
			previewFromLook->currentText() : QString("current scene state");
		setStatus("Simulating “" + fromName + "” → “" + nameField->text() + "” on the design canvases. Live output is unchanged.");
		if (previewFeedback) previewFeedback->setText("Playing “" + fromName + "” → “" + nameField->text() + "”. Live output is unchanged.");
		previewClock.restart(); previewProgress->setValue(0); previewDraft(0); previewTimer.start(16);
	});
	connect(&previewTimer, &QTimer::timeout, this, [this] {
		const int progress = int(std::min<qint64>(100, previewClock.elapsed() * 100 / std::max(1, durationField->value())));
		previewProgress->setValue(progress);
		if (progress >= 100) {
			previewTimer.stop();
			if (previewFeedback) previewFeedback->setText("Preview ended. Live output is unchanged. Save edits, then Run saved look live to send it to output.");
		}
	});
	visualCanvas->beginEdit = [this] { rememberDraft(); };
	visualCanvas->transformed = [this](qint64 draftId, QPointF delta, double factorX, double factorY,
		int anchorCorner, bool crop) {
		const qint64 original = draftIds.key(draftId, -1);
		OBSSceneItem item = draftItem(original);
		if (!item || obs_sceneitem_locked(item)) return;
		const bool included = includeDraftItem(original);
		const QPolygonF before = anchorCorner >= 0 ? motionItemPolygon(item) : QPolygonF{};
		Transform value = capture(item);
		value.pos.x += float(delta.x()); value.pos.y += float(delta.y());
		if (crop && anchorCorner >= 0) {
			obs_source_t *source = obs_sceneitem_get_source(item);
			const int width = source ? int(obs_source_get_width(source)) : 0;
			const int height = source ? int(obs_source_get_height(source)) : 0;
			if (width > 1 && height > 1) {
				const int visibleWidth = width - value.crop.left - value.crop.right;
				const int visibleHeight = height - value.crop.top - value.crop.bottom;
				const int xChange = int(std::lround(visibleWidth * (1.0 - factorX)));
				const int yChange = int(std::lround(visibleHeight * (1.0 - factorY)));
				const int draggedCorner = (anchorCorner + 2) % 4;
				if (draggedCorner == 0 || draggedCorner == 3)
					value.crop.left = std::clamp(value.crop.left + xChange, 0, width - value.crop.right - 1);
				else value.crop.right = std::clamp(value.crop.right + xChange, 0, width - value.crop.left - 1);
				if (draggedCorner == 0 || draggedCorner == 1)
					value.crop.top = std::clamp(value.crop.top + yChange, 0, height - value.crop.bottom - 1);
				else value.crop.bottom = std::clamp(value.crop.bottom + yChange, 0, height - value.crop.top - 1);
				if (value.boundsType != OBS_BOUNDS_NONE) {
					value.bounds.x *= float(factorX); value.bounds.y *= float(factorY);
				}
			}
		} else if (value.boundsType == OBS_BOUNDS_NONE) {
			value.scale.x *= float(factorX); value.scale.y *= float(factorY);
		} else {
			if (std::abs(factorX - factorY) > 0.0001)
				value.boundsType = OBS_BOUNDS_STRETCH;
			value.bounds.x *= float(factorX); value.bounds.y *= float(factorY);
		}
		apply(item, value, true);
		if (anchorCorner >= 0 && anchorCorner < before.size()) {
			const QPolygonF after = motionItemPolygon(item);
			if (anchorCorner < after.size()) {
				const QPointF correction = before.at(anchorCorner) - after.at(anchorCorner);
				value.pos.x += float(correction.x()); value.pos.y += float(correction.y());
				apply(item, value, true);
			}
		}
		if (included) refreshDraftRows();
		refreshSummary();
	};
	portraitCanvas->beginEdit = visualCanvas->beginEdit;
	portraitCanvas->transformed = visualCanvas->transformed;

	workspace->addWidget(canvasCard);
	workspace->addWidget(layerRail);
	workspace->addWidget(inspector);
	workspace->setStretchFactor(0, 1);
	workspace->setSizes({950, 230, 310});
	inspector->hide();
	auto *advancedButton = new QToolButton;
	advancedButton->setText("Settings ▸");
	advancedButton->setCheckable(true);
	advancedButton->setToolTip("Timing, source details, stage behaviour and close-up options.");
	commandRow->addWidget(advancedButton);
	connect(advancedButton, &QToolButton::toggled, inspector, [this, inspector, layerRail, advancedButton](bool open) {
		inspector->setVisible(open);
		layerRail->setVisible(!open && kindField->currentData().toString() == "layout");
		advancedButton->setText(open ? "Layers" : "Settings");
	});

	itemTree = new QTreeWidget;
	itemTree->setHeaderLabels({"", "Source", "Visibility", "Layer"});
	itemTree->setColumnHidden(0, true);
	itemTree->setRootIsDecorated(false);
	itemTree->header()->setStretchLastSection(false);
	itemTree->header()->setSectionResizeMode(1, QHeaderView::Stretch);
	itemTree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
	itemTree->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
	itemTree->setMinimumHeight(130);
	form->addRow(itemTree);
	auto *selectionTools = new QWidget;
	auto *selectionRow = new QHBoxLayout(selectionTools);
	selectionRow->setContentsMargins(0, 0, 0, 0);
	for (const bool include : {true, false}) {
		auto *button = new QPushButton(include ? "Save all sources" : "Leave all as is");
		button->setToolTip(include ? "Save the current visibility and placement of every source on this canvas."
					  : "Keep the current visibility and placement of every source on this canvas when the Look runs.");
		selectionRow->addWidget(button);
		connect(button, &QPushButton::clicked, this, [this, include] {
			const auto state = include ? Qt::Checked : Qt::Unchecked;
			bool changed = false;
			{
				const QSignalBlocker blocker(itemTree);
				for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
					auto *item = itemTree->topLevelItem(row);
					if (item->checkState(0) == state) continue;
					if (!changed) rememberDraft();
					item->setCheckState(0, state);
					changed = true;
				}
			}
			if (!changed) return;
			refreshDraftRows();
			refreshSummary();
		});
	}
	form->addRow(selectionTools);
	auto updateMode = [this, form, timingForm, presets, centerFocus, canvasHelp, selectionTools,
		layerRail, addSource, advancedButton] {
		const bool punch = kindField->currentData().toString() == "punch";
		layerRail->setVisible(!punch && !advancedButton->isChecked());
		addSource->setVisible(!punch);
		lookTools->setVisible(!punch && visualSelectedItem >= 0);
		form->setRowVisible(sourceField, punch);
		form->setRowVisible(zoomField->parentWidget(), punch);
		form->setRowVisible(presets, punch);
		form->setRowVisible(centerFocus, punch);
		form->setRowVisible(itemTree, !punch);
		form->setRowVisible(selectionTools, !punch);
		timingForm->setRowVisible(holdField->parentWidget(), punch);
		timingForm->setRowVisible(restoreField, punch);
		canvasHelp->setText(punch ? "3  FRAME CAMERA   ·   Drag the crosshair; cyan shows the crop."
			: "3  ARRANGE SOURCES   ·   Choose below, drag to move, scroll to resize.");
	};
	connect(kindField, &QComboBox::currentIndexChanged, editor, updateMode);
	updateMode();
	summaryLabel = new QLabel;
	summaryLabel->setWordWrap(true);
	summaryLabel->setObjectName("Muted");
	detailsLayout->addWidget(summaryLabel);
	summaryLabel->hide();
	auto *buttons = new QHBoxLayout;
	saveButton = new QPushButton("Save look");
	saveButton->setToolTip("Save the current source positions, visibility and layer order in this Look");
	saveButton->setObjectName("Primary");
	auto *run = new QPushButton("Run saved look live");
	run->setToolTip("Save edits first. Within the same Stage, sources move to this Look. From another Stage, its Stage transition reveals the finished Look.");
	auto *stop = new QPushButton("STOP + RESTORE");
	auto *remove = new QPushButton("DELETE");
	buttons->addWidget(saveButton);
	buttons->addWidget(run);
	buttons->addWidget(stop);
	stop->hide();
	connect(moreMenu->addAction("Stop movement and restore"), &QAction::triggered, stop, &QPushButton::click);
	buttons->addStretch();
	buttons->addWidget(remove);
	remove->hide();
	connect(moreMenu->addAction("Delete this look"), &QAction::triggered, remove, &QPushButton::click);
	detailsLayout->addLayout(buttons);
	statusLabel = new QLabel("Choose an action or create one. Running changes the real output; editing does not.");
	statusLabel->setWordWrap(true);
	statusLabel->setObjectName("Muted");
	detailsLayout->addWidget(statusLabel);
	splitter->addWidget(details);
	splitter->setStretchFactor(1, 1);
	splitter->setSizes({46, 900});

	connect(newPunch, &QPushButton::clicked, this, [this] {
		if (!mayLeaveDraft()) return;
		editingId.clear();
		loadActionIntoEditor(QJsonObject{{"kind", "punch"}, {"name", "Camera close-up"}, {"policy", "switch"},
			{"zoomPercent", 150}, {"durationMs", 250}, {"holdMs", 5000}, {"restore", true}});
	});

	connect(newLayout, &QPushButton::clicked, this, [this] {
		if (!mayLeaveDraft()) return;
		bool ok = false;
		const QString name = QInputDialog::getText(editor, "Create a stage look", "Name this look (Game, Chatting, BRB, Printer…)", QLineEdit::Normal, "Chatting", &ok);
		if (ok && !name.trimmed().isEmpty()) createLook(name.trimmed(), false);
	});
	connect(moreMenu->addAction("Duplicate this look…"), &QAction::triggered, duplicateLook, &QPushButton::click);
	connect(duplicateLook, &QPushButton::clicked, this, [this] {
		if (!mayLeaveDraft()) return;
		bool ok = false;
		const QString name = QInputDialog::getText(editor, "Duplicate look", "Name the new look", QLineEdit::Normal, nameField->text() + " copy", &ok);
		if (ok && !name.trimmed().isEmpty()) createLook(name.trimmed(), true);
	});
	connect(editLook, &QPushButton::clicked, this, [this, advancedButton] {
		if (!nameField || nameField->text().trimmed().isEmpty()) {
			setStatus("Choose a Look above, or create one with + New look.", true);
			return;
		}
		advancedButton->setChecked(false);
		if (itemTree && !itemTree->currentItem()) {
			for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
				QTreeWidgetItem *item = itemTree->topLevelItem(row);
				if (item->checkState(0) == Qt::Checked) {
					itemTree->setCurrentItem(item);
					break;
				}
			}
		}
		setStatus("Editing “" + nameField->text() + "”. Choose a layer on the right or click a preview, arrange it, then Save look. Live output is unchanged.");
	});
	connect(actionList, &QListWidget::currentItemChanged, this, [this](QListWidgetItem *item) {
		if (!item) return;
		loadActionIntoEditor(actionByIdentity(item->data(Qt::UserRole).toString()));
		QTimer::singleShot(0, this, [this] { refreshNavigation(); });
	});
	connect(stagePicker, &QComboBox::currentIndexChanged, this, [this] {
		if (!mayLeaveDraft()) { refreshNavigation(); return; }
		const QString group = stagePicker->currentData().toString();
		for (int row = 0; row < actionList->count(); ++row) {
			const QJsonObject action = actionByIdentity(actionList->item(row)->data(Qt::UserRole).toString());
			const QString actionGroup = action.value("stage").toString().isEmpty() ?
				(action.value("container").toString().startsWith("PW ") ? action.value("container").toString() : QString("Other moves")) :
				action.value("stage").toString();
			if (actionGroup == group) { actionList->setCurrentRow(row); break; }
		}
		refreshNavigation();
	});
	connect(lookPicker, &QComboBox::currentIndexChanged, this, [this] {
		const QString id = lookPicker->currentData().toString();
		if (id.isEmpty() || id == editingId) return;
		if (!mayLeaveDraft()) { refreshNavigation(); return; }
		for (int row = 0; row < actionList->count(); ++row)
			if (actionList->item(row)->data(Qt::UserRole).toString() == id) {
				actionList->setCurrentRow(row); break;
			}
	});
	connect(kindField, &QComboBox::currentIndexChanged, this, [this] { if (!loadingDraft) resetDraft(); populateItems(); refreshDraftRows(); refreshSummary(); if (!loadingDraft) refreshPreviewChoices(); });
	connect(policyField, &QComboBox::currentIndexChanged, this, [this] { refreshSummary(); });
	connect(stageField, &QComboBox::currentIndexChanged, this, [this] { refreshSummary(); if (!loadingDraft) refreshPreviewChoices(); });
	connect(sceneField, &QComboBox::currentIndexChanged, this, [this] {
		visualSelectedItem = -1;
		if (!loadingDraft) {
			parkedDrafts.clear(); loadedTargets = {}; pairedContainer.clear();
			mainContainer = sceneField->currentData().toString();
			resetDraft();
		}
		if (itemTree) itemTree->clear();
		populateSources();
		populateItems();
		refreshDraftRows();
		refreshSummary();
		syncVisualCanvas();
		if (!loadingDraft) refreshPreviewChoices();
	});
	connect(sourceField, &QComboBox::currentIndexChanged, this, [this] { refreshSummary(); syncVisualCanvas(); });
	connect(zoomField, &QSpinBox::valueChanged, this, [this] { refreshSummary(); syncVisualCanvas(); });
	connect(durationField, &QSpinBox::valueChanged, this, [this] { refreshSummary(); });
	connect(holdField, &QSpinBox::valueChanged, this, [this] { refreshSummary(); });
	connect(restoreField, &QCheckBox::toggled, this, [this] { refreshSummary(); });
	connect(returnStageField, &QCheckBox::toggled, this, [this] { refreshSummary(); });
	connect(itemTree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *entry) {
		if (entry) visualSelectedItem = entry->data(0, Qt::UserRole).toString().toLongLong();
		refreshSourceChips();
		syncVisualCanvas();
	});
	connect(saveButton, &QPushButton::clicked, this, [this] { saveEditorAction(); });
	connect(remove, &QPushButton::clicked, this, [this] { deleteEditorAction(); });
	connect(run, &QPushButton::clicked, this, [this] {
		if (draftDirty) { setStatus("Save this arrangement before running it on the live output.", true); return; }
		if (editingId.isEmpty()) saveEditorAction();
		if (editingId.isEmpty()) return;
		const QJsonObject result = runAction(editingId);
		setStatus(result.value("message").toString(), !result.value("ok").toBool());
	});
	connect(stop, &QPushButton::clicked, this, [this] {
		const QJsonObject result = stopAction({}, true);
		setStatus(result.value("message").toString(), !result.value("ok").toBool());
	});
	auto *restoreLastButton = new QPushButton("RESTORE LAST");
	restoreLastButton->setToolTip("Restore sources from the last completed layout action.");
	buttons->insertWidget(3, restoreLastButton);
	restoreLastButton->hide();
	connect(moreMenu->addAction("Restore last layout"), &QAction::triggered, restoreLastButton, &QPushButton::click);
	connect(restoreLastButton, &QPushButton::clicked, this, [this] {
		const QJsonObject result = restoreLast();
		setStatus(result.value("message").toString(), !result.value("ok").toBool());
	});

	refreshEditor();
	const QString firstActionId = editingId;
	if (!firstActionId.isEmpty()) {
		auto *initialLoad = new QTimer(editor);
		initialLoad->setInterval(500);
		connect(initialLoad, &QTimer::timeout, this, [this, initialLoad, firstActionId, attempts = 0]() mutable {
			if (!editor || editingId != firstActionId || ++attempts > 40) {
				initialLoad->stop();
				initialLoad->deleteLater();
				return;
			}
			const QJsonObject action = actionByIdentity(firstActionId);
			const QString container = action.value("container").toString();
			if (sceneField->currentData().toString() != container || !itemTree->topLevelItemCount() || !draftScene) {
				populateScenes();
				loadActionIntoEditor(action);
			}
			if (sceneField->currentData().toString() == container && itemTree->topLevelItemCount() && draftScene) {
				initialLoad->stop();
				initialLoad->deleteLater();
			}
		});
		initialLoad->start();
	}
	if (actions.isEmpty())
		newPunch->click();
	return editor;
}

void PulseMotionEngine::refreshEditor()
{
	populateStages();
	populateScenes();
	if (actionList) {
		const QString selected = editingId;
		actionList->clear();
		for (const QJsonValue &value : actions) {
			const QJsonObject action = value.toObject();
			auto *item = new QListWidgetItem(action.value("name").toString("Unnamed action"), actionList);
			item->setText(item->text() + "\n" + (action.value("kind") == "punch" ? "Close-up" : "Layout")
				+ "  ·  " + QString::number(action.value("durationMs").toInt()) + " ms");
			item->setData(Qt::UserRole, action.value("id").toString());
			item->setToolTip(action.value("summary").toString());
			if (action.value("draft").toBool()) item->setText(item->text() + "  ·  REVIEW");
			if (action.value("id").toString() == selected) actionList->setCurrentItem(item);
		}
		if (!actionList->currentItem() && actionList->count()) {
			int preferred = 0;
			for (int row = 0; row < actionList->count(); ++row) {
				const QJsonObject candidate = actionByIdentity(actionList->item(row)->data(Qt::UserRole).toString());
				if (candidate.value("stage").toString().startsWith("PW ")) { preferred = row; break; }
			}
			actionList->setCurrentRow(preferred);
		}
	}
	refreshNavigation();
	populateSources();
	populateItems();
	refreshDraftRows();
	if (actionList && actionList->currentItem())
		loadActionIntoEditor(actionByIdentity(actionList->currentItem()->data(Qt::UserRole).toString()));
	refreshSummary();
	syncVisualCanvas();
}

void PulseMotionEngine::refreshNavigation()
{
	if (!stagePicker || !lookPicker || !actionList) return;
	QStringList groups;
	QHash<QString, int> counts;
	for (const QJsonValue &value : actions) {
		const QJsonObject action = value.toObject();
		if (action.value("collection").toString() != motionCollection()) continue;
		const QString group = action.value("stage").toString().isEmpty() ?
			(action.value("container").toString().startsWith("PW ") ? action.value("container").toString() : QString("Other moves")) :
			action.value("stage").toString();
		if (!counts.contains(group)) groups.append(group);
		counts[group]++;
	}
	const QJsonObject current = actionByIdentity(editingId);
	const QString currentGroup = current.value("stage").toString().isEmpty() ?
		(current.value("container").toString().startsWith("PW ") ? current.value("container").toString() : QString("Other moves")) :
		current.value("stage").toString();
	if (!current.isEmpty()) selectedStageGroup = currentGroup;
	std::stable_sort(groups.begin(), groups.end(), [](const QString &a, const QString &b) {
		return a.startsWith("PW ") && !b.startsWith("PW ");
	});
	if (!groups.contains(selectedStageGroup)) selectedStageGroup = groups.value(0);
	const QSignalBlocker stageBlocker(stagePicker);
	stagePicker->clear();
	for (const QString &group : groups)
		stagePicker->addItem(group.startsWith("PW ") ? group.mid(3) : group, group);
	stagePicker->setCurrentIndex(std::max(0, stagePicker->findData(selectedStageGroup)));
	stagePicker->setVisible(stagePicker->count() > 5);
	const QSignalBlocker lookBlocker(lookPicker);
	lookPicker->clear();
	for (const QJsonValue &value : actions) {
		const QJsonObject action = value.toObject();
		if (action.value("collection").toString() != motionCollection()) continue;
		const QString group = action.value("stage").toString().isEmpty() ?
			(action.value("container").toString().startsWith("PW ") ? action.value("container").toString() : QString("Other moves")) :
			action.value("stage").toString();
		if (group != selectedStageGroup) continue;
		const QString id = action.value("id").toString();
		const QString label = action.value("name").toString().section(" · ", -1);
		lookPicker->addItem(label, id);
	}
	lookPicker->setCurrentIndex(std::max(0, lookPicker->findData(editingId)));
	auto renderStrip = [this](QWidget *cards, QComboBox *picker, const QString &emptyText) {
		if (!cards || !picker) return;
		auto *row = static_cast<QHBoxLayout *>(cards->layout());
		while (QLayoutItem *child = row->takeAt(0)) {
			delete child->widget();
			delete child;
		}
		for (int index = 0; index < picker->count(); ++index) {
			auto *choice = new QPushButton(picker->itemText(index), cards);
			choice->setObjectName("PulseWeaverMotionStageChoice");
			choice->setCheckable(true);
			choice->setChecked(index == picker->currentIndex());
			choice->setAccessibleName("Choose " + picker->itemText(index));
			row->addWidget(choice);
			connect(choice, &QPushButton::clicked, this, [picker, index] { picker->setCurrentIndex(index); });
		}
		if (!picker->count()) {
			auto *hint = new QLabel(emptyText, cards);
			hint->setObjectName("Muted");
			row->addWidget(hint);
		}
		row->addStretch();
	};
	renderStrip(stageCards, stagePicker, "Build a show to add stages");
	renderStrip(lookCards, lookPicker, "Choose a stage to see its looks");
}

QJsonArray PulseMotionEngine::sceneCatalogue() const
{
	QJsonArray result;
	QSet<QString> known;
	obs_frontend_source_list scenes{};
	obs_frontend_get_scenes(&scenes);
	for (size_t index = 0; index < scenes.sources.num; ++index) {
		obs_source_t *source = scenes.sources.array[index];
		if (PulseEditor::IsHud(source)) continue;
		const QString name = QString::fromUtf8(obs_source_get_name(source));
		if (!name.isEmpty() && !known.contains(name)) {
			known.insert(name);
			result.append(QJsonObject{{"name", name}, {"kind", "scene"}});
		}
	}
	obs_frontend_source_list_free(&scenes);
	QPair<QJsonArray *, QSet<QString> *> context(&result, &known);
	obs_enum_all_sources([](void *data, obs_source_t *source) {
		auto *pair = static_cast<QPair<QJsonArray *, QSet<QString> *> *>(data);
		if (!obs_scene_from_source(source) || PulseEditor::IsHud(source)) return true;
		const QString name = QString::fromUtf8(obs_source_get_name(source));
		if (!name.isEmpty() && !pair->second->contains(name)) {
			pair->second->insert(name);
			pair->first->append(QJsonObject{{"name", name}, {"kind", "scene"}});
		}
		return true;
	}, &context);
	obs_enum_all_sources([](void *data, obs_source_t *source) {
		auto *pair = static_cast<QPair<QJsonArray *, QSet<QString> *> *>(data);
		if (!obs_group_from_source(source) || PulseEditor::IsHud(source)) return true;
		const QString name = QString::fromUtf8(obs_source_get_name(source));
		if (!name.isEmpty() && !pair->second->contains(name)) {
			pair->second->insert(name);
			pair->first->append(QJsonObject{{"name", name}, {"kind", "group"}});
		}
		return true;
	}, &context);
	return result;
}

QJsonArray PulseMotionEngine::itemCatalogue(const QString &container) const
{
	QJsonArray result;
	obs_source_t *source = motionSource(container);
	obs_scene_t *scene = source ? obs_scene_from_source(source) : nullptr;
	if (!scene && source) scene = obs_group_from_source(source);
	if (scene) {
		obs_scene_enum_items(scene, [](obs_scene_t *, obs_sceneitem_t *item, void *data) {
			auto *array = static_cast<QJsonArray *>(data);
			obs_source_t *source = obs_sceneitem_get_source(item);
			const uint32_t flags = source ? obs_source_get_output_flags(source) : 0;
			if (source && (flags & OBS_SOURCE_VIDEO)) {
				array->append(QJsonObject{{"itemId", QString::number(obs_sceneitem_get_id(item))},
					{"source", QString::fromUtf8(obs_source_get_name(source))},
					{"visible", obs_sceneitem_visible(item)},
					{"locked", obs_sceneitem_locked(item)},
					{"group", obs_sceneitem_is_group(item)}});
			}
			return true;
		}, &result);
	}
	obs_source_release(source);
	return result;
}

void PulseMotionEngine::selectEditorStage(const QString &stage)
{
	if (!stageField) return;
	int row = stageField->findData(stage);
	// A just-created Stage can reach the editor before the main selector reloads.
	// Retain that identity instead of silently assigning an unrelated older Stage.
	if (row < 0) {
		stageField->addItem(stage.isEmpty() ? QString("No Stage") : stage, stage);
		row = stageField->count() - 1;
	}
	stageField->setCurrentIndex(row);
}

void PulseMotionEngine::populateStages()
{
	if (!stageField) return;
	const QString selected = stageField->currentData().toString();
	stageField->blockSignals(true);
	stageField->clear();
	if (auto *selector = stageSelector()) {
		for (int index = 0; index < selector->count(); ++index) {
			const QString name = rawStageName(selector, index);
			stageField->addItem(name, name);
		}
	}
	selectEditorStage(selected);
	stageField->blockSignals(false);
}

void PulseMotionEngine::populateScenes()
{
	if (!sceneField) return;
	const QString selected = sceneField->currentData().toString();
	sceneField->blockSignals(true);
	sceneField->clear();
	for (const QJsonValue &value : sceneCatalogue()) {
		const QJsonObject row = value.toObject();
		const QString name = row.value("name").toString();
		sceneField->addItem(name + (row.value("kind") == "group" ? "  ·  group" : ""), name);
	}
	int row = sceneField->findData(selected);
	if (row < 0) {
		OBSSourceAutoRelease current = obs_frontend_get_current_scene();
		row = current ? sceneField->findData(QString::fromUtf8(obs_source_get_name(current))) : -1;
	}
	if (row >= 0) sceneField->setCurrentIndex(row);
	sceneField->blockSignals(false);
}

void PulseMotionEngine::populateSources()
{
	if (!sourceField || !sceneField) return;
	const QString selected = sourceField->currentData().toString();
	sourceField->blockSignals(true);
	sourceField->clear();
	for (const QJsonValue &value : itemCatalogue(sceneField->currentData().toString())) {
		const QJsonObject row = value.toObject();
		const QString encoded = row.value("itemId").toString() + "|" + row.value("source").toString();
		sourceField->addItem(row.value("source").toString(), encoded);
	}
	const int row = sourceField->findData(selected);
	if (row >= 0) sourceField->setCurrentIndex(row);
	sourceField->blockSignals(false);
}

void PulseMotionEngine::populateItems()
{
	if (!itemTree || !sceneField || !kindField) return;
	const QSignalBlocker blocker(itemTree);
	QSet<QString> selected;
	for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
		QTreeWidgetItem *item = itemTree->topLevelItem(row);
		if (item->checkState(0) == Qt::Checked) selected.insert(item->data(0, Qt::UserRole).toString());
	}
	itemTree->clear();
	const bool layout = kindField->currentData().toString() == "layout";
	itemTree->setVisible(layout);
	if (!layout) return;
	for (const QJsonValue &value : itemCatalogue(sceneField->currentData().toString())) {
		const QJsonObject row = value.toObject();
		const QString key = row.value("itemId").toString();
		auto *item = new QTreeWidgetItem(itemTree, {"", row.value("source").toString(),
			"", ""});
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		item->setCheckState(0, selected.contains(key) ? Qt::Checked : Qt::Unchecked);
		item->setData(0, Qt::UserRole, key);
		item->setData(1, Qt::UserRole, row.value("source").toString());
		item->setData(2, Qt::UserRole, row.value("visible").toBool());
		auto *visibility = createVisibilityButton(item, itemTree);
		item->setSizeHint(2, visibility->sizeHint());
		itemTree->setItemWidget(item, 2, visibility);
	}
}

QJsonObject PulseMotionEngine::actionByIdentity(const QString &identity) const
{
	for (const QJsonValue &value : actions) {
		const QJsonObject action = value.toObject();
		if (action.value("id").toString() == identity || action.value("name").toString().compare(identity, Qt::CaseInsensitive) == 0)
			return action;
	}
	return {};
}

void PulseMotionEngine::loadActionIntoEditor(const QJsonObject &action)
{
	if (!nameField) return;
	loadingDraft = true;
	previewTimer.stop();
	parkedDrafts.clear();
	loadedTargets = action.value("items").toArray();
	mainContainer = action.value("container").toString(action.value("scene").toString());
	pairedContainer.clear();
	if (QComboBox *selector = stageSelector()) {
		const int stage = findStage(action.value("stage").toString());
		if (stage >= 0) {
			const QJsonObject config = QJsonDocument::fromJson(selector->itemData(stage).toString().toUtf8()).object();
			if (config.value("horizontal").toString() == mainContainer)
				pairedContainer = config.value("vertical").toString();
		}
	}
	if (pairedContainer.isEmpty() && action.value("kind").toString() == "layout") {
		for (const QJsonValue &value : loadedTargets) {
			const QString container = value.toObject().value("container").toString();
			if (!container.isEmpty() && container != mainContainer) {
				pairedContainer = container;
				break;
			}
		}
	}
	editingId = action.value("id").toString();
	nameField->setText(action.value("name").toString());
	kindField->setCurrentIndex(std::max(0, kindField->findData(action.value("kind").toString("punch"))));
	policyField->setCurrentIndex(std::max(0, policyField->findData(action.value("policy").toString("switch"))));
	selectEditorStage(action.value("stage").toString());
	const int sceneRow = sceneField->findData(action.value("container").toString(action.value("scene").toString()));
	if (sceneRow >= 0) sceneField->setCurrentIndex(sceneRow);
	if (mainContainer.isEmpty()) mainContainer = sceneField->currentData().toString();
	populateSources();
	const QString target = action.value("itemId").toString() + "|" + action.value("source").toString();
	int sourceRow = sourceField->findData(target);
	if (sourceRow < 0 && !action.value("itemId").toString().isEmpty()) {
		for (int row = 0; row < sourceField->count(); ++row)
			if (sourceField->itemData(row).toString().section('|', 0, 0) == action.value("itemId").toString()) {
				sourceRow = row; break;
			}
	}
	if (sourceRow >= 0) sourceField->setCurrentIndex(sourceRow);
	zoomField->setValue(action.value("zoomPercent").toInt(150));
	durationField->setValue(action.value("durationMs").toInt(action.value("kind") == "punch" ? 250 : PulseShow::DefaultMovementDurationMs));
	holdField->setValue(action.value("holdMs").toInt(5000));
	restoreField->setChecked(action.value("restore").toBool(action.value("kind") == "punch"));
	returnStageField->setChecked(action.value("returnStage").toBool());
	editorFocus = QPointF(std::clamp(action.value("focusX").toDouble(0.5), 0.0, 1.0),
		std::clamp(action.value("focusY").toDouble(0.42), 0.0, 1.0));
	visualSelectedItem = action.value("itemId").toString().toLongLong();
	populateItems();
	const QJsonArray items = action.value("items").toArray();
	const QSignalBlocker blocker(itemTree);
	for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
		QTreeWidgetItem *treeItem = itemTree->topLevelItem(row);
		const QString id = treeItem->data(0, Qt::UserRole).toString();
		const bool checked = std::any_of(items.begin(), items.end(), [this, &id](const QJsonValue &value) {
			return value.toObject().value("itemId").toString() == id &&
				value.toObject().value("container").toString(mainContainer) == mainContainer;
		});
		treeItem->setCheckState(0, checked ? Qt::Checked : Qt::Unchecked);
	}
	resetDraft(action.value("items").toArray());
	loadingDraft = false;
	if (!pairedContainer.isEmpty()) {
		activateDraft(pairedContainer);
		activateDraft(mainContainer);
	}
	refreshSummary();
	syncVisualCanvas();
	refreshPreviewChoices();
	setStatus(action.value("draft").toBool() ? "Imported draft: review the layers and Save look before running it."
		: "Editing “" + nameField->text() + "”. Choose a layer or click a preview, arrange it, then Save look. Live output is unchanged.");
	draftDirty = false;
	if (saveButton) saveButton->setText("Save look");
}

bool PulseMotionEngine::mayLeaveDraft()
{
	if (!draftDirty) return true;
	const auto choice = QMessageBox::question(editor, "Save this look?",
		"You have changes to “" + nameField->text() + "”. Save them before choosing another look?",
		QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
	if (choice == QMessageBox::Cancel) return false;
	if (choice == QMessageBox::Save) { saveEditorAction(); return !draftDirty; }
	return true;
}

QJsonObject PulseMotionEngine::editorAction() const
{
	QJsonObject action{{"version", 1},
		{"id", editingId.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : editingId},
		{"name", cleanName(nameField ? nameField->text() : QString(), "Unnamed action")},
		{"kind", kindField ? kindField->currentData().toString() : QString("punch")},
		{"activateScene", kindField && kindField->currentData().toString() == "layout"},
		{"policy", policyField ? policyField->currentData().toString() : QString("switch")},
		{"stage", stageField ? stageField->currentData().toString() : QString()},
		{"container", mainContainer.isEmpty() && sceneField ? sceneField->currentData().toString() : mainContainer},
		{"zoomPercent", zoomField ? zoomField->value() : 150},
		{"focusX", editorFocus.x()},
		{"focusY", editorFocus.y()},
		{"durationMs", durationField ? durationField->value() : PulseShow::DefaultMovementDurationMs},
		{"holdMs", holdField ? holdField->value() : 5000},
		{"restore", restoreField && restoreField->isChecked()},
		{"returnStage", returnStageField && returnStageField->isChecked()},
		{"repeat", "restart"}};
	// Editing an imported/newer Look must not silently replace its movement
	// profile with the legacy slide when the operator saves its arrangement.
	if (action.value("kind").toString() == "layout")
		action.insert("motionStyle", actionByIdentity(editingId).value("motionStyle").toString() == "legacy" ? "legacy" : "reflow");
	if (sourceField) {
		const QStringList target = sourceField->currentData().toString().split('|');
		action.insert("itemId", target.value(0));
		action.insert("source", target.mid(1).join("|"));
		if (OBSSceneItem item = resolveItem(action.value("container").toString(), target.value(0).toLongLong(),
							    action.value("source").toString(), true))
			action.insert("sourceUuid", QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item))));
	}
	QJsonArray items;
	if (action.value("kind") == "layout" && itemTree) {
		const QString container = draftContainer;
		for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
			QTreeWidgetItem *treeItem = itemTree->topLevelItem(row);
			if (treeItem->checkState(0) != Qt::Checked) continue;
			const qint64 id = treeItem->data(0, Qt::UserRole).toString().toLongLong();
			const QString source = treeItem->data(1, Qt::UserRole).toString();
			OBSSceneItem item = draftItem(id);
			if (!item) item = resolveItem(container, id, source, false);
			if (!item) continue;
			items.append(QJsonObject{{"container", container}, {"itemId", QString::number(id)}, {"source", source},
				{"sourceUuid", QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item)))},
				{"sourceWidth", int(obs_source_get_width(obs_sceneitem_get_source(item)))},
				{"sourceHeight", int(obs_source_get_height(obs_sceneitem_get_source(item)))},
				{"transform", serialize(capture(item))}});
		}
		for (auto it = parkedDrafts.cbegin(); it != parkedDrafts.cend(); ++it) {
			if (it.key() == draftContainer) continue;
			for (qint64 id : it->controlled) {
				auto *item = obs_scene_find_sceneitem_by_id(it->scene, it->ids.value(id, -1));
				if (!item) continue;
				items.append(QJsonObject{{"container", it.key()}, {"itemId", QString::number(id)},
					{"source", QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(item)))},
					{"sourceUuid", QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item)))},
					{"sourceWidth", int(obs_source_get_width(obs_sceneitem_get_source(item)))},
					{"sourceHeight", int(obs_source_get_height(obs_sceneitem_get_source(item)))},
					{"transform", serialize(capture(item))}});
			}
		}
	}
	action.insert("items", items);
	QString summary;
	if (action.value("policy") == "switch") summary = "Switch to " + action.value("stage").toString() + ", then ";
	else if (action.value("policy") == "only") summary = "On " + action.value("stage").toString() + ", ";
	else summary = "On the current Stage, ";
	if (action.value("kind") == "punch")
		summary += "zoom " + action.value("source").toString() + " to " + QString::number(action.value("zoomPercent").toInt()) + "%";
	else
		summary += "move " + QString::number(items.size()) + " source" + (items.size() == 1 ? "" : "s") + " to the saved layout";
	if (action.value("restore").toBool()) summary += ", then restore";
	action.insert("summary", summary + ".");
	return action;
}

void PulseMotionEngine::saveEditorAction()
{
	QJsonObject action = editorAction();
	char *collection = obs_frontend_get_current_scene_collection();
	action.insert("collection", QString::fromUtf8(collection ? collection : ""));
	bfree(collection);
	if (action.value("container").toString().isEmpty()) {
		setStatus("Choose a scene or group first.", true);
		return;
	}
	if (action.value("kind") == "punch" && action.value("source").toString().isEmpty()) {
		setStatus("Choose the camera or source to zoom.", true);
		return;
	}
	if (action.value("kind") == "layout" && action.value("items").toArray().isEmpty()) {
		setStatus("Choose Show or Hide for at least one source in this Look.", true);
		return;
	}
	action.remove("draft");
	const QJsonArray before = actions;
	bool replaced = false;
	for (int index = 0; index < actions.size(); ++index) {
		if (actions[index].toObject().value("id") == action.value("id")) {
			actions[index] = action;
			replaced = true;
			break;
		}
	}
	if (!replaced) actions.append(action);
	editingId = action.value("id").toString();
	if (!save()) { actions = before; return; }
	refreshEditor();
	setStatus("Saved “" + action.value("name").toString() + "”. Use Run saved look live to send it to output, or trigger it through Lumia.");
	emitEvent("motion_catalogue_changed", {{"action", editingId}});
}

void PulseMotionEngine::deleteEditorAction()
{
	if (editingId.isEmpty()) return;
	const QJsonArray before = actions;
	for (int index = 0; index < actions.size(); ++index) {
		if (actions[index].toObject().value("id") == editingId) {
			actions.removeAt(index);
			break;
		}
	}
	if (!save()) { actions = before; return; }
	editingId.clear();
	refreshEditor();
	setStatus("Action deleted. Existing external bindings will report that it no longer exists.");
	emitEvent("motion_catalogue_changed");
}

void PulseMotionEngine::refreshSummary()
{
	if (!summaryLabel || !kindField) return;
	const QJsonObject action = editorAction();
	summaryLabel->setText("THIS BUTTON WILL:  " + action.value("summary").toString());
	const bool punch = action.value("kind") == "punch";
	sourceField->setVisible(punch);
	zoomField->setVisible(punch);
	holdField->setVisible(punch);
	restoreField->setVisible(punch);
	stageField->setEnabled(action.value("policy") != "current");
	returnStageField->setEnabled(action.value("policy") == "switch");
	syncVisualCanvas();
}

void PulseMotionEngine::syncVisualCanvas()
{
	if (!visualCanvas || !sceneField || !kindField) return;
	const bool punch = kindField->currentData().toString() == "punch";
	QSet<qint64> controlled;
	qint64 selected = visualSelectedItem;
	if (punch && sourceField) {
		selected = sourceField->currentData().toString().section('|', 0, 0).toLongLong();
		visualSelectedItem = selected;
	} else if (itemTree) {
		for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
			QTreeWidgetItem *item = itemTree->topLevelItem(row);
			if (item->checkState(0) == Qt::Checked) controlled.insert(item->data(0, Qt::UserRole).toString().toLongLong());
		}
	}
	obs_source_t *draftSource = nullptr;
	if (!punch && draftScene) {
		selected = draftIds.value(selected, -1);
		QSet<qint64> draftControlled;
		for (qint64 id : controlled) if (draftIds.contains(id)) draftControlled.insert(draftIds.value(id));
		controlled = draftControlled;
		if (previewScene) {
			selected = previewIds.value(selected, -1);
			controlled.clear();
		}
		draftSource = obs_scene_get_source(previewScene ? previewScene.Get() : draftScene.Get());
	}
	auto updateCanvas = [&](PulseMotionCanvas *canvas, const QString &container) {
		if (!canvas) return;
		canvas->setVisible(!container.isEmpty());
		if (container == draftContainer) {
			canvas->setMotionState(container, selected, controlled, punch, editorFocus,
				zoomField ? zoomField->value() / 100.0 : 1.5, draftSource);
		} else {
			const auto parked = parkedDrafts.value(container);
			const auto preview = pairedPreviews.value(container);
			canvas->setMotionState(container, -1, {}, false, {}, 1.0,
				previewScene && preview.scene ? obs_scene_get_source(preview.scene) :
				parked.scene ? obs_scene_get_source(parked.scene) : nullptr);
		}
	};
	updateCanvas(visualCanvas, mainContainer);
	updateCanvas(portraitCanvas, pairedContainer);
	if (editor) {
		for (const auto &[name, container] : std::vector<std::pair<QString, QString>>{
			{"MotionPortraitLabel", pairedContainer}, {"MotionLandscapeLabel", mainContainer}}) {
			if (auto *label = editor->findChild<QLabel *>(name))
				label->setStyleSheet(container == draftContainer ? "color:#76caff;font-weight:600;" : "color:#aebdd0;");
		}
	}
}

void PulseMotionEngine::visualCanvasInteraction(qint64 itemId, const QPointF &focus, bool toggleLayoutItem)
{
	if (!kindField || !sourceField || !itemTree) return;
	if (kindField->currentData().toString() == "layout") itemId = draftIds.key(itemId, -1);
	visualSelectedItem = itemId;
	if (kindField->currentData().toString() == "punch") {
		for (int row = 0; row < sourceField->count(); ++row) {
			if (sourceField->itemData(row).toString().section('|', 0, 0).toLongLong() == itemId) {
				sourceField->setCurrentIndex(row);
				break;
			}
		}
		editorFocus = QPointF(std::clamp(focus.x(), 0.0, 1.0), std::clamp(focus.y(), 0.0, 1.0));
	} else if (toggleLayoutItem) {
		for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
			QTreeWidgetItem *item = itemTree->topLevelItem(row);
			if (item->data(0, Qt::UserRole).toString().toLongLong() != itemId) continue;
			itemTree->setCurrentItem(item);
			break;
		}
	}
	refreshSummary();
	syncVisualCanvas();
	refreshSourceChips();
}


namespace {
std::vector<obs_sceneitem_t *> motionItems(obs_scene_t *scene)
{
	std::vector<obs_sceneitem_t *> result;
	if (scene) obs_scene_enum_items(scene, [](obs_scene_t *, obs_sceneitem_t *item, void *data) {
		static_cast<std::vector<obs_sceneitem_t *> *>(data)->push_back(item);
		return true;
	}, &result);
	return result;
}

obs_sceneitem_t *motionAddSource(obs_scene_t *scene, obs_source_t *source)
{
	// Imported scenes can have a counter lower than manually assigned item IDs.
	qint64 nextId = 1;
	for (auto *existing : motionItems(scene))
		nextId = std::max(nextId, obs_sceneitem_get_id(existing) + 1);
	auto *item = obs_scene_add(scene, source);
	if (item && obs_sceneitem_get_id(item) < nextId)
		obs_sceneitem_set_id(item, nextId);
	return item;
}
}

void PulseMotionEngine::resetDraft(const QJsonArray &saved)
{
	if (!recordingPairedSwap) pairedSwapState = 0;
	previewTimer.stop();
	previewScene = nullptr;
	draftIds.clear();
	draftScene = nullptr;
	undoStates.clear(); redoStates.clear();
	draftContainer = sceneField ? sceneField->currentData().toString() : QString();
	OBSSourceAutoRelease source = motionSource(draftContainer);
	obs_scene_t *scene = source ? obs_scene_from_source(source) : nullptr;
	if (!scene && source) scene = obs_group_from_source(source);
	if (!scene) return;
	OBSSceneAutoRelease copy = obs_scene_duplicate(scene, "Motion editor draft", OBS_SCENE_DUP_PRIVATE_REFS);
	draftScene = copy;
	const auto originals = motionItems(scene), copies = motionItems(draftScene);
	for (size_t i = 0; i < std::min(originals.size(), copies.size()); ++i)
		draftIds.insert(obs_sceneitem_get_id(originals[i]), obs_sceneitem_get_id(copies[i]));
	applyDraftSnapshot(saved);
	if (previewProgress) { const QSignalBlocker blocker(previewProgress); previewProgress->setValue(100); }
}

void PulseMotionEngine::activateDraft(const QString &container)
{
	if (container.isEmpty() || container == draftContainer || !sceneField) return;
	ParkedDraft parked;
	parked.scene = draftScene;
	parked.ids = draftIds;
	parked.undo = undoStates; parked.redo = redoStates;
	for (int row = 0; itemTree && row < itemTree->topLevelItemCount(); ++row) {
		auto *item = itemTree->topLevelItem(row);
		if (item->checkState(0) == Qt::Checked)
			parked.controlled.insert(item->data(0, Qt::UserRole).toString().toLongLong());
	}
	if (!draftContainer.isEmpty()) parkedDrafts.insert(draftContainer, parked);
	previewTimer.stop(); previewScene = nullptr;
	const QSignalBlocker sceneBlocker(sceneField);
	int index = sceneField->findData(container);
	if (index < 0) { sceneField->addItem(container, container); index = sceneField->count() - 1; }
	sceneField->setCurrentIndex(index);
	const QSignalBlocker treeBlocker(itemTree);
	itemTree->clear();
	populateSources(); populateItems();
	if (parkedDrafts.contains(container)) {
		const auto existing = parkedDrafts.value(container);
		draftContainer = container; draftScene = existing.scene; draftIds = existing.ids;
		undoStates = existing.undo; redoStates = existing.redo;
		for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
			auto *item = itemTree->topLevelItem(row);
			item->setCheckState(0, existing.controlled.contains(item->data(0, Qt::UserRole).toString().toLongLong()) ? Qt::Checked : Qt::Unchecked);
		}
	} else {
		resetDraft(loadedTargets);
		const bool newLook = editingId.isEmpty() && loadedTargets.isEmpty();
		for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
			auto *item = itemTree->topLevelItem(row);
			const QString id = item->data(0, Qt::UserRole).toString();
			const bool controlled = newLook || std::any_of(loadedTargets.cbegin(), loadedTargets.cend(),
				[&](const QJsonValue &value) {
					const auto target = value.toObject();
					return target.value("container").toString(mainContainer) == container &&
						target.value("itemId").toString() == id;
				});
			item->setCheckState(0, controlled ? Qt::Checked : Qt::Unchecked);
		}
	}
	visualSelectedItem = -1;
	refreshDraftRows(); syncVisualCanvas();
}

bool PulseMotionEngine::includeDraftItem(qint64 originalId)
{
	const QSignalBlocker blocker(itemTree);
	for (int row = 0; itemTree && row < itemTree->topLevelItemCount(); ++row) {
		auto *item = itemTree->topLevelItem(row);
		if (item->data(0, Qt::UserRole).toString().toLongLong() != originalId) continue;
		if (item->checkState(0) == Qt::Checked) return false;
		item->setCheckState(0, Qt::Checked);
		return true;
	}
	return false;
}

void PulseMotionEngine::addDraftSource(QString selected)
{
	if (!draftScene) return;
	QStringList names;
	obs_enum_sources([](void *opaque, obs_source_t *source) {
		if (!obs_scene_from_source(source) && !obs_group_from_source(source) &&
			(obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO))
			static_cast<QStringList *>(opaque)->append(QString::fromUtf8(obs_source_get_name(source)));
		return true;
	}, &names);
	names.removeDuplicates(); names.sort(Qt::CaseInsensitive);
	if (selected.isEmpty()) {
	QInputDialog picker(editor);
	picker.setWindowTitle("Add an existing source");
	picker.setLabelText("Find a source for " + draftContainer + ". It starts hidden. Other Looks leave it as is until you include it.");
	picker.setComboBoxItems(names);
	picker.setComboBoxEditable(true);
	picker.setOkButtonText("Add source");
	picker.resize(560, 160);
	if (auto *combo = picker.findChild<QComboBox *>()) {
		combo->setInsertPolicy(QComboBox::NoInsert);
		combo->setCurrentIndex(-1);
		combo->lineEdit()->setPlaceholderText("Search your existing sources…");
		combo->completer()->setFilterMode(Qt::MatchContains);
		combo->completer()->setCaseSensitivity(Qt::CaseInsensitive);
	}
	if (picker.exec() != QDialog::Accepted) return;
	selected = picker.textValue().trimmed();
	}
	if (!names.contains(selected)) { setStatus("Choose an existing source from the search results.", true); return; }
	OBSSourceAutoRelease owner = motionSource(draftContainer);
	OBSSourceAutoRelease source = motionSource(selected);
	obs_scene_t *scene = owner ? obs_scene_from_source(owner) : nullptr;
	if (!scene || !source) { setStatus("The scene or source is no longer available.", true); return; }
	for (auto *item : motionItems(scene)) {
		if (obs_sceneitem_get_source(item) == source.Get()) {
			setStatus("That source is already in this canvas. Select it below to arrange it."); return;
		}
	}
	Execution protection;
	const auto existing = motionItems(scene);
	if (!existing.empty()) {
		Track track; track.item = OBSSceneItem(existing.front()); protection.tracks.push_back(track);
		QString error;
		if (!preserveOriginals(protection, error)) { setStatus(error, true); return; }
	}
	QJsonObject action = editorAction();
	// Hide the new item in the same scene lock as insertion, before a live
	// render can see it. Only the current draft opts in to controlling it.
	struct Addition {
		obs_source_t *source;
		OBSSceneItem item;
	} addition{source.Get(), {}};
	obs_scene_atomic_update(scene, [](void *data, obs_scene_t *owner) {
		auto &add = *static_cast<Addition *>(data);
		add.item = OBSSceneItem(motionAddSource(owner, add.source));
		if (add.item) obs_sceneitem_set_visible(add.item, false);
	}, &addition);
	const OBSSceneItem &item = addition.item;
	if (!item) { setStatus("Could not add the source.", true); return; }
	QJsonArray targets = action.value("items").toArray();
	targets.append(QJsonObject{{"container", draftContainer}, {"itemId", QString::number(obs_sceneitem_get_id(item))},
		{"source", selected}, {"sourceUuid", QString::fromUtf8(obs_source_get_uuid(source))},
		{"transform", serialize(capture(item))}});
	action.insert("items", targets);
	const QString canvas = draftContainer;
	const qint64 id = obs_sceneitem_get_id(item);
	obs_frontend_save();
	loadActionIntoEditor(action);
	activateDraft(canvas);
	visualSelectedItem = id;
	refreshSourceChips(); syncVisualCanvas();
	draftDirty = true;
	if (saveButton) saveButton->setText("Save look •");
	setStatus("Added “" + selected + "” hidden. Choose Show and save this Look when ready. Other Looks leave it as is.");
}

void PulseMotionEngine::adaptPortrait()
{
	if (pairedContainer.isEmpty() || mainContainer.isEmpty()) {
		setStatus("Choose a stage with both landscape and portrait scenes first.", true); return;
	}
	const QJsonObject original = editorAction();
	const QString portrait = pairedContainer;
	OBSSourceAutoRelease mainSource = motionSource(mainContainer);
	OBSSourceAutoRelease portraitSource = motionSource(portrait);
	obs_scene_t *scene = portraitSource ? obs_scene_from_source(portraitSource) : nullptr;
	if (!scene || !mainSource) return;
	const float mainWidth = float(obs_source_get_width(mainSource));
	const float mainHeight = float(obs_source_get_height(mainSource));
	const float width = float(obs_source_get_width(portraitSource));
	const float height = float(obs_source_get_height(portraitSource));
	if (mainWidth <= 0 || mainHeight <= 0 || width <= 0 || height <= 0) return;
	QJsonArray landscape;
	for (const auto &value : original.value("items").toArray())
		if (value.toObject().value("container").toString(mainContainer) == mainContainer) landscape.append(value);
	if (landscape.isEmpty()) return;
	bool captureLayout = false;
	for (const auto &value : landscape) {
		const auto target = value.toObject();
		OBSSourceAutoRelease source = motionSource(target.value("source").toString());
		const QString type = source ? QString::fromUtf8(obs_source_get_id(source)) : QString();
		if (deserialize(target.value("transform").toObject()).visible && (type == "game_capture" || type == "monitor_capture")) captureLayout = true;
	}
	activateDraft(portrait);
	const QJsonArray previous = draftSnapshot();
	for (const auto &value : landscape) {
		QString name = value.toObject().value("source").toString();
		if (name == "Chatty") name = "vert chatty";
		if (!obs_scene_find_source(scene, name.toUtf8().constData())) {
			addDraftSource(name);
			if (!obs_scene_find_source(scene, name.toUtf8().constData())) return;
		}
	}
	QJsonArray targets = landscape;
	std::vector<std::pair<obs_sceneitem_t *, Transform>> portraitTargets;
	for (auto *item : motionItems(scene)) {
		obs_source_t *source = obs_sceneitem_get_source(item);
		if (!(obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO)) continue;
		const QString name = QString::fromUtf8(obs_source_get_name(source));
		Transform adapted = capture(item);
		adapted.visible = false;
		for (const auto &value : landscape) {
			const auto target = value.toObject();
			QString mapped = target.value("source").toString();
			if (mapped == "Chatty") mapped = "vert chatty";
			if (mapped != name) continue;
			adapted = deserialize(target.value("transform").toObject());
			const float sourceWidth = float(obs_source_get_width(source));
			const float sourceHeight = float(obs_source_get_height(source));
			const float boxWidth = adapted.boundsType == OBS_BOUNDS_NONE ? sourceWidth * adapted.scale.x : adapted.bounds.x;
			const float boxHeight = adapted.boundsType == OBS_BOUNDS_NONE ? sourceHeight * adapted.scale.y : adapted.bounds.y;
			adapted.pos = {adapted.pos.x * width / mainWidth, adapted.pos.y * height / mainHeight};
			adapted.bounds = {boxWidth * width / mainWidth, boxHeight * height / mainHeight};
			adapted.boundsType = OBS_BOUNDS_SCALE_INNER;
			adapted.boundsAlignment = 0;
			adapted.alignment = OBS_ALIGN_TOP | OBS_ALIGN_LEFT;
			adapted.scale = {1, 1};
			const bool camera = QString::fromUtf8(obs_source_get_id(source)) == "dshow_input" ||
				name.contains("facecam", Qt::CaseInsensitive) || name.contains("printer", Qt::CaseInsensitive);
			if (camera && boxWidth > mainWidth * .8f) adapted.boundsType = OBS_BOUNDS_SCALE_OUTER;
			else if (camera && sourceWidth > 0) adapted.bounds.y = adapted.bounds.x * sourceHeight / sourceWidth;
			const QString type = QString::fromUtf8(obs_source_get_id(source));
			if (captureLayout && name.contains("facecam", Qt::CaseInsensitive) && adapted.visible) {
				adapted.pos = {0, 0}; adapted.bounds = {width, height * .32f}; adapted.boundsType = OBS_BOUNDS_SCALE_INNER;
			}
			if (captureLayout && (type == "game_capture" || type == "monitor_capture") && adapted.visible) {
				adapted.pos = {0, height * .32f}; adapted.bounds = {width, height * .68f};
				adapted.boundsType = type == "game_capture" ? OBS_BOUNDS_SCALE_OUTER : OBS_BOUNDS_SCALE_INNER;
			}
			break;
		}
		if (name == "vert chatty") {
			adapted.pos = {0, 0}; adapted.scale = {1, 1}; adapted.crop = {}; adapted.rotation = 0;
			adapted.boundsType = OBS_BOUNDS_NONE; adapted.locked = true; adapted.visible = true;
		}
		portraitTargets.emplace_back(item, adapted);
	}
	std::stable_sort(portraitTargets.begin(), portraitTargets.end(), [](const auto &a, const auto &b) { return a.second.order < b.second.order; });
	int order = 0;
	for (auto &[item, transform] : portraitTargets) {
		transform.order = order++;
		targets.append(QJsonObject{{"container", portrait}, {"itemId", QString::number(obs_sceneitem_get_id(item))},
			{"source", QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(item)))}, {"transform", serialize(transform)}});
	}
	QJsonObject action = original;
	action.insert("items", targets);
	loadActionIntoEditor(action);
	activateDraft(portrait);
	undoStates.push_back(previous);
	draftDirty = true;
	if (saveButton) saveButton->setText("Save look •");
	setStatus("Portrait adapted. Review the framing, then save. Chatty remains full canvas; Undo restores the previous draft.");
}

void PulseMotionEngine::chooseQuickLayout()
{
	if (!draftScene || !kindField || kindField->currentData().toString() != "layout" || pairedContainer.isEmpty()) {
		setStatus("Choose a saved stage look with landscape and portrait canvases first.", true);
		return;
	}
	struct Choice { QString name; QString uuid; double area; };
	std::vector<Choice> choices;
	for (auto it = draftIds.cbegin(); it != draftIds.cend(); ++it) {
		OBSSceneItem item = draftItem(it.key());
		if (!item) continue;
		obs_source_t *source = obs_sceneitem_get_source(item);
		const QString name = QString::fromUtf8(obs_source_get_name(source));
		const QString uuid = QString::fromUtf8(obs_source_get_uuid(source));
		const Transform frame = capture(item);
		if (frame.locked || motionGraphicSwitch(name, source) ||
			std::any_of(choices.begin(), choices.end(), [&](const Choice &choice) { return choice.uuid == uuid; })) continue;
		const double width = frame.boundsType == OBS_BOUNDS_NONE ?
			std::max(1, int(obs_source_get_width(source))) * std::abs(frame.scale.x) : frame.bounds.x;
		const double height = frame.boundsType == OBS_BOUNDS_NONE ?
			std::max(1, int(obs_source_get_height(source))) * std::abs(frame.scale.y) : frame.bounds.y;
		choices.push_back({name, uuid, frame.visible ? width * height : 0.0});
	}
	if (choices.size() < 2) {
		setStatus("Add two content sources to this stage with + Source, then choose their layout.", true);
		return;
	}
	std::stable_sort(choices.begin(), choices.end(), [](const Choice &a, const Choice &b) { return a.area > b.area; });
	QDialog dialog(editor);
	dialog.setWindowTitle("Choose sources and layout");
	auto *layout = new QVBoxLayout(&dialog);
	auto *help = new QLabel("Choose the large source and the supporting source. Both canvases change in the preview only; Save look makes this arrangement available on output.", &dialog);
	help->setWordWrap(true);
	layout->addWidget(help);
	auto *form = new QFormLayout;
	layout->addLayout(form);
	auto *main = new QComboBox(&dialog);
	auto *support = new QComboBox(&dialog);
	for (const Choice &choice : choices) {
		main->addItem(choice.name, choice.uuid);
		support->addItem(choice.name, choice.uuid);
	}
	support->setCurrentIndex(1);
	form->addRow("Large source", main);
	form->addRow("Supporting source", support);
	auto *style = new QComboBox(&dialog);
	style->addItem("Main + corner", "corner");
	style->addItem("Side by side", "split");
	style->addItem("Full screen main", "full");
	form->addRow("Layout", style);
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
	buttons->button(QDialogButtonBox::Ok)->setText("Preview layout");
	layout->addWidget(buttons);
	connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	if (dialog.exec() != QDialog::Accepted) return;
	const QString mainUuid = main->currentData().toString();
	const QString supportUuid = support->currentData().toString();
	if (mainUuid == supportUuid) {
		setStatus("Choose two different sources. Use Full screen main to hide the supporting source.", true);
		return;
	}
	const QString activeCanvas = draftContainer;
	const QString otherCanvas = activeCanvas == mainContainer ? pairedContainer : mainContainer;
	auto itemsForCurrent = [this, &mainUuid, &supportUuid] {
		std::pair<qint64, qint64> ids{-1, -1};
		for (auto it = draftIds.cbegin(); it != draftIds.cend(); ++it) {
			OBSSceneItem item = draftItem(it.key());
			if (!item) continue;
			const QString uuid = QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item)));
			if (uuid == mainUuid) ids.first = it.key();
			if (uuid == supportUuid) ids.second = it.key();
		}
		return ids;
	};
	const auto firstIds = itemsForCurrent();
	activateDraft(otherCanvas);
	const auto otherIds = itemsForCurrent();
	activateDraft(activeCanvas);
	if (firstIds.first < 0 || firstIds.second < 0 || otherIds.first < 0 || otherIds.second < 0) {
		setStatus("Both sources must be in both canvases. Use + Source on the missing canvas, then try again.", true);
		return;
	}
	const QString selectedStyle = style->currentData().toString();
	recordingPairedSwap = true;
	auto applyCurrent = [this, &mainUuid, &supportUuid, &selectedStyle] {
		rememberDraft();
		const float width = float(obs_source_get_width(obs_scene_get_source(draftScene)));
		const float height = float(obs_source_get_height(obs_scene_get_source(draftScene)));
		const bool portrait = draftContainer == pairedContainer;
		for (auto it = draftIds.cbegin(); it != draftIds.cend(); ++it) {
			OBSSceneItem item = draftItem(it.key());
			if (!item) continue;
			obs_source_t *source = obs_sceneitem_get_source(item);
			const QString uuid = QString::fromUtf8(obs_source_get_uuid(source));
			const QString name = QString::fromUtf8(obs_source_get_name(source));
			Transform frame = capture(item);
			if (frame.locked || motionGraphicSwitch(name, source)) continue;
			const bool isMain = uuid == mainUuid;
			const bool isSupport = uuid == supportUuid;
			if (!isMain && !isSupport) { frame.visible = false; apply(item, frame, true); includeDraftItem(it.key()); continue; }
			frame.visible = isMain || selectedStyle != "full";
			frame.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
			frame.boundsAlignment = OBS_ALIGN_CENTER;
			frame.boundsCrop = true;
			frame.boundsType = OBS_BOUNDS_SCALE_OUTER;
			frame.scale = {frame.scale.x < 0 ? -1.0f : 1.0f, frame.scale.y < 0 ? -1.0f : 1.0f};
			frame.order = isMain ? 0 : 1;
			if (portrait) {
				frame.pos = isMain ? vec2{0, height / 3} : vec2{0, 0};
				frame.bounds = isMain ? vec2{width, height * 2 / 3} : vec2{width, height / 3};
			} else if (selectedStyle == "split") {
				frame.pos = isMain ? vec2{0, 0} : vec2{width / 2, 0};
				frame.bounds = {width / 2, height};
			} else {
				frame.pos = isMain ? vec2{0, 0} : vec2{width * .72f, height * .04f};
				frame.bounds = isMain ? vec2{width, height} : vec2{width * .25f, height * .28f};
			}
			if (selectedStyle == "full" && isMain) { frame.pos = {0, 0}; frame.bounds = {width, height}; }
			apply(item, frame, true);
			includeDraftItem(it.key());
		}
		refreshDraftRows();
	};
	applyCurrent();
	activateDraft(otherCanvas);
	applyCurrent();
	activateDraft(activeCanvas);
	recordingPairedSwap = false;
	pairedSwapCanvases = {activeCanvas, otherCanvas};
	pairedSwapState = 1;
	refreshDraftRows();
	syncVisualCanvas();
	setStatus("Previewing " + style->currentText() + " with “" + main->currentText() + "” and “" + support->currentText() + "”. Review both canvases, then Save look.");
}

void PulseMotionEngine::swapFocus()
{
	if (!draftScene || !kindField || kindField->currentData().toString() != "layout") {
		setStatus("Choose a stage look first.", true); return;
	}
	struct Candidate { QString name; qint64 id; double area; };
	std::vector<Candidate> candidates;
	for (auto it = draftIds.cbegin(); it != draftIds.cend(); ++it) {
		OBSSceneItem item = draftItem(it.key());
		if (!item) continue;
		const Transform frame = capture(item);
		const QString name = QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(item)));
		obs_source_t *source = obs_sceneitem_get_source(item);
		if (!frame.visible || frame.locked || motionGraphicSwitch(name, source)) continue;
		const double width = frame.boundsType == OBS_BOUNDS_NONE ?
			(std::max(0, int(obs_source_get_width(source)) - frame.crop.left - frame.crop.right) * std::abs(frame.scale.x)) : frame.bounds.x;
		const double height = frame.boundsType == OBS_BOUNDS_NONE ?
			(std::max(0, int(obs_source_get_height(source)) - frame.crop.top - frame.crop.bottom) * std::abs(frame.scale.y)) : frame.bounds.y;
		if (width > 0 && height > 0) candidates.push_back({name, it.key(), width * height});
	}
	std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) { return a.area > b.area; });
	if (candidates.size() < 2) { setStatus("This look needs two visible, unlocked content sources to swap.", true); return; }
	const Candidate main = candidates.front();
	Candidate supporting = candidates[1];
	for (size_t i = 1; i < candidates.size(); ++i)
		if (candidates[i].id == visualSelectedItem) { supporting = candidates[i]; break; }
	const QString activeCanvas = draftContainer;
	recordingPairedSwap = true;
	auto swapInCurrent = [this, &main, &supporting]() {
		OBSSceneItem first, second;
		for (auto it = draftIds.cbegin(); it != draftIds.cend(); ++it) {
			OBSSceneItem item = draftItem(it.key());
			if (!item) continue;
			const QString name = QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(item)));
			if (name == main.name && !first) first = item;
			if (name == supporting.name && !second) second = item;
		}
		if (!first || !second || first == second) return false;
		rememberDraft();
		Transform firstFrame = capture(first), secondFrame = capture(second);
		auto visibleSize = [](obs_sceneitem_t *item, const Transform &frame) {
			obs_source_t *source = obs_sceneitem_get_source(item);
			const float width = frame.boundsType == OBS_BOUNDS_NONE ?
				float(std::max(1, int(obs_source_get_width(source)) - frame.crop.left - frame.crop.right)) * std::abs(frame.scale.x) : frame.bounds.x;
			const float height = frame.boundsType == OBS_BOUNDS_NONE ?
				float(std::max(1, int(obs_source_get_height(source)) - frame.crop.top - frame.crop.bottom)) * std::abs(frame.scale.y) : frame.bounds.y;
			return vec2{std::max(1.0f, width), std::max(1.0f, height)};
		};
		const vec2 firstSlot = visibleSize(first, firstFrame);
		const vec2 secondSlot = visibleSize(second, secondFrame);
		std::swap(firstFrame.pos, secondFrame.pos);
		firstFrame.bounds = secondSlot;
		secondFrame.bounds = firstSlot;
		std::swap(firstFrame.order, secondFrame.order);
		for (Transform *frame : {&firstFrame, &secondFrame}) {
			frame->alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
			frame->boundsType = OBS_BOUNDS_SCALE_OUTER;
			frame->boundsAlignment = OBS_ALIGN_CENTER;
			frame->boundsCrop = true;
			frame->visible = true;
		}
		apply(first, firstFrame, true);
		apply(second, secondFrame, true);
		refreshDraftRows();
		return true;
	};
	if (!swapInCurrent()) {
		recordingPairedSwap = false;
		setStatus("These sources cannot be swapped in the selected canvas.", true); return;
	}
	const QString otherCanvas = activeCanvas == mainContainer ? pairedContainer : mainContainer;
	bool bothSwapped = false;
	if (!otherCanvas.isEmpty()) {
		activateDraft(otherCanvas);
		bothSwapped = swapInCurrent();
		activateDraft(activeCanvas);
	}
	recordingPairedSwap = false;
	pairedSwapCanvases = bothSwapped ? QStringList{activeCanvas, otherCanvas} : QStringList{};
	pairedSwapState = bothSwapped ? 1 : 0;
	refreshDraftRows(); syncVisualCanvas();
	setStatus("Swapped “" + main.name + "” and “" + supporting.name + "”. Review both canvases, then save this look.");
}

void PulseMotionEngine::pinOverlayAcrossLooks()
{
	OBSSceneItem selected = draftItem(visualSelectedItem);
	if (!selected) { setStatus("Select the overlay first.", true); return; }
	const QString sourceName = QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(selected)));
	editDraft("overlay");
	const QJsonObject edited = editorAction();
	const QJsonArray before = actions;
	int changed = 0;
	for (int index = 0; index < actions.size(); ++index) {
		QJsonObject action = actions[index].toObject();
		if (action.value("collection").toString() != motionCollection() || action.value("kind") != "layout") continue;
		if (action.value("id").toString() == editingId) action = edited;
		QStringList containers{action.value("container").toString()};
		if (auto *selector = stageSelector()) {
			const int row = findStage(action.value("stage").toString());
			if (row >= 0) containers.append(QJsonDocument::fromJson(selector->itemData(row).toString().toUtf8()).object().value("vertical").toString());
		}
		QJsonArray targets = action.value("items").toArray();
		bool updated = false;
		for (const QString &container : containers) {
			if (container.isEmpty()) continue;
			OBSSceneItem item = resolveItem(container, 0, sourceName, false);
			if (!item) continue;
			Transform t = capture(item);
			t.pos = {0, 0}; t.scale = {1, 1}; t.crop = {}; t.rotation = 0;
			t.alignment = OBS_ALIGN_TOP | OBS_ALIGN_LEFT; t.boundsType = OBS_BOUNDS_NONE; t.locked = true; t.visible = true;
			QJsonObject target{{"container", container}, {"source", sourceName},
				{"itemId", QString::number(obs_sceneitem_get_id(item))}, {"transform", serialize(t)}};
			bool replaced = false;
			for (int i = 0; i < targets.size(); ++i) {
				const auto old = targets[i].toObject();
				if (old.value("container").toString(action.value("container").toString()) == container && old.value("source").toString() == sourceName) {
					targets[i] = target; replaced = true; break;
				}
			}
			if (!replaced) targets.append(target);
			updated = true;
		}
		if (updated) {
			action.insert("collection", motionCollection()); action.insert("items", targets);
			actions[index] = action; ++changed;
		}
	}
	if (!save()) { actions = before; return; }
	refreshEditor();
	setStatus("Saved full-canvas “" + sourceName + "” in " + QString::number(changed) + " looks. Its internal layout stays under external control.");
	emitEvent("motion_catalogue_changed");
}

OBSSceneItem PulseMotionEngine::draftItem(qint64 originalId) const
{
	return draftScene && draftIds.contains(originalId) ? OBSSceneItem(obs_scene_find_sceneitem_by_id(draftScene, draftIds.value(originalId))) : OBSSceneItem{};
}

QJsonArray PulseMotionEngine::draftSnapshot() const
{
	QJsonArray result;
	QSet<qint64> controlled;
	for (int row = 0; itemTree && row < itemTree->topLevelItemCount(); ++row) {
		const auto *entry = itemTree->topLevelItem(row);
		if (entry->checkState(0) == Qt::Checked)
			controlled.insert(entry->data(0, Qt::UserRole).toString().toLongLong());
	}
	for (auto it = draftIds.cbegin(); it != draftIds.cend(); ++it) {
		OBSSceneItem item = draftItem(it.key());
		if (!item) continue;
		result.append(QJsonObject{{"itemId", QString::number(it.key())}, {"container", draftContainer},
			{"source", QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(item)))},
			{"sourceUuid", QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item)))},
			{"sourceWidth", int(obs_source_get_width(obs_sceneitem_get_source(item)))},
			{"sourceHeight", int(obs_source_get_height(obs_sceneitem_get_source(item)))},
			{"draftControlsSource", controlled.contains(it.key())},
			{"transform", serialize(capture(item))}});
	}
	return result;
}

namespace {
void orderLookLayers(obs_scene_t *scene, const QHash<obs_sceneitem_t *, qint64> &orders);
}

void PulseMotionEngine::applyDraftSnapshot(const QJsonArray &snapshot)
{
	std::vector<std::pair<OBSSceneItem, Transform>> states;
	QHash<qint64, bool> controlled;
	for (const auto &value : snapshot) {
		const auto row = value.toObject();
		if (row.value("container").toString(mainContainer) != draftContainer) continue;
		const qint64 id = row.value("itemId").toString().toLongLong();
		OBSSceneItem item = draftItem(id);
		if (item && (row.value("sourceUuid").toString().isEmpty() ||
			QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item))) == row.value("sourceUuid").toString())) {
			states.emplace_back(item, savedTransformForSource(row, obs_sceneitem_get_source(item)));
			if (row.value("draftControlsSource").isBool())
				controlled.insert(id, row.value("draftControlsSource").toBool());
		}
	}
	QHash<obs_sceneitem_t *, qint64> orders;
	for (auto &[item, transform] : states) {
		apply(item, transform, true, false);
		orders.insert(item.Get(), transform.order);
	}
	orderLookLayers(draftScene, orders);
	if (itemTree && !controlled.isEmpty()) {
		const QSignalBlocker blocker(itemTree);
		for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
			auto *entry = itemTree->topLevelItem(row);
			const qint64 id = entry->data(0, Qt::UserRole).toString().toLongLong();
			if (controlled.contains(id)) entry->setCheckState(0, controlled.value(id) ? Qt::Checked : Qt::Unchecked);
		}
	}
	refreshDraftRows();
}

void PulseMotionEngine::rememberDraft()
{
	if (loadingDraft || !draftScene) return;
	if (!recordingPairedSwap) pairedSwapState = 0;
	draftDirty = true;
	if (saveButton) saveButton->setText("Save look •");
	previewTimer.stop(); previewScene = nullptr;
	if (previewProgress) { const QSignalBlocker blocker(previewProgress); previewProgress->setValue(100); }
	undoStates.push_back(draftSnapshot());
	if (undoStates.size() > 50) undoStates.erase(undoStates.begin());
	redoStates.clear();
}

void PulseMotionEngine::refreshDraftRows()
{
	if (!itemTree) return;
	const QSignalBlocker blocker(itemTree);
	for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
		auto *entry = itemTree->topLevelItem(row);
		OBSSceneItem item = draftItem(entry->data(0, Qt::UserRole).toString().toLongLong());
		if (item) {
			entry->setData(2, Qt::UserRole, obs_sceneitem_visible(item));
			entry->setText(3, QString::number(obs_sceneitem_get_order_position(item)));
		}
		if (auto *button = qobject_cast<QToolButton *>(itemTree->itemWidget(entry, 2)))
			updateVisibilityButton(button, entry);
	}
	refreshSourceChips();
}

QToolButton *PulseMotionEngine::createVisibilityButton(const QTreeWidgetItem *row, QWidget *parent)
{
	auto *button = new QToolButton(parent);
	button->setObjectName("PulseWeaverMotionVisibility");
	button->setAccessibleName("Saved visibility for " + row->text(1));
	button->setFocusPolicy(Qt::StrongFocus);
	button->setPopupMode(QToolButton::InstantPopup);
	button->setToolButtonStyle(Qt::ToolButtonTextOnly);
	const qint64 itemId = row->data(0, Qt::UserRole).toString().toLongLong();
	const QString container = sceneField->currentData().toString();
	auto *menu = new QMenu(button);
	auto *choices = new QActionGroup(menu);
	for (const auto &[label, mode] : std::initializer_list<std::pair<const char *, LookVisibility>>{{"Show", LookVisibility::Show},
		     {"Hide", LookVisibility::Hide}, {"Leave as is", LookVisibility::LeaveAsIs}}) {
		auto *choice = menu->addAction(label);
		choice->setCheckable(true);
		choice->setData(int(mode));
		choices->addAction(choice);
		connect(choice, &QAction::triggered, this, [this, container, itemId, mode] {
			if (container == draftContainer) setDraftVisibility(itemId, mode);
		});
	}
	button->setMenu(menu);
	button->setText("Leave as is");
	button->setFixedWidth(button->sizeHint().width());
	updateVisibilityButton(button, row);
	return button;
}

void PulseMotionEngine::updateVisibilityButton(QToolButton *button, const QTreeWidgetItem *row) const
{
	const bool controlled = row->checkState(0) == Qt::Checked;
	const LookVisibility mode = !controlled ? LookVisibility::LeaveAsIs :
		row->data(2, Qt::UserRole).toBool() ? LookVisibility::Show : LookVisibility::Hide;
	for (auto *choice : button->menu()->actions()) {
		const bool current = choice->data().toInt() == int(mode);
		choice->setChecked(current);
		if (current) button->setText(choice->text());
	}
	const QString tip = controlled ?
		button->text() + " this source and save its placement when the Look runs." :
		QString("Leave as is keeps this source’s visibility and placement when the Look runs.");
	button->setToolTip(tip);
	button->setAccessibleDescription(tip);
}

void PulseMotionEngine::setDraftVisibility(qint64 originalId, LookVisibility visibility)
{
	if (!itemTree || loadingDraft) return;
	OBSSceneItem item = draftItem(originalId);
	if (!item) return;
	for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
		auto *entry = itemTree->topLevelItem(row);
		if (entry->data(0, Qt::UserRole).toString().toLongLong() != originalId) continue;
		const bool controlled = visibility != LookVisibility::LeaveAsIs;
		const bool shown = visibility == LookVisibility::Show;
		if ((entry->checkState(0) == Qt::Checked) == controlled &&
		    (!controlled || obs_sceneitem_visible(item) == shown))
			return;
		rememberDraft();
		{
			const QSignalBlocker blocker(itemTree);
			entry->setCheckState(0, controlled ? Qt::Checked : Qt::Unchecked);
		}
		if (controlled)
			obs_sceneitem_set_visible(item, shown);
		else {
			obs_source_t *source = obs_sceneitem_get_source(item);
			OBSSceneItem live = resolveItem(draftContainer, originalId, entry->text(1), false,
				QString::fromUtf8(obs_source_get_uuid(source)));
			if (live) obs_sceneitem_set_visible(item, obs_sceneitem_visible(live));
		}
		refreshDraftRows();
		refreshSummary();
		return;
	}
}

void PulseMotionEngine::refreshSourceChips()
{
	if (!sourceChips || !itemTree) return;
	QLayout *layout = sourceChips->layout();
	while (QLayoutItem *child = layout->takeAt(0)) {
		if (child->widget()) child->widget()->deleteLater();
		delete child;
	}
	std::vector<QTreeWidgetItem *> layers;
	for (int row = 0; row < itemTree->topLevelItemCount(); ++row)
		layers.push_back(itemTree->topLevelItem(row));
	std::stable_sort(layers.begin(), layers.end(), [](const auto *left, const auto *right) {
		return left->text(3).toInt() > right->text(3).toInt();
	});
	QString selectedName;
	for (QTreeWidgetItem *entry : layers)
		if (entry->data(0, Qt::UserRole).toString().toLongLong() == visualSelectedItem)
			selectedName = entry->text(1);
	if (selectedSourceLabel) selectedSourceLabel->setText(selectedName);
	if (lookTools && kindField)
		lookTools->setVisible(kindField->currentData().toString() == "layout" && !selectedName.isEmpty());
	for (QTreeWidgetItem *entry : layers) {
		const qint64 itemId = entry->data(0, Qt::UserRole).toString().toLongLong();
		auto *chip = new QWidget(sourceChips);
		auto *chipRow = new QHBoxLayout(chip);
		chipRow->setContentsMargins(0, 0, 0, 0);
		chipRow->setSpacing(4);
		auto *select = new MotionSourceButton(chip);
		const QString sourceName = entry->text(1);
		select->setText(sourceName);
		select->setToolTip("Select and arrange " + sourceName);
		select->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
		select->setObjectName("PulseWeaverMotionSourceChoice");
		select->setProperty("pulseSelected", itemId == visualSelectedItem);
		chipRow->addWidget(select, 1);
		chipRow->addWidget(createVisibilityButton(entry, chip));
		layout->addWidget(chip);
		connect(select, &QToolButton::clicked, this, [this, itemId] {
			for (int index = 0; index < itemTree->topLevelItemCount(); ++index)
				if (itemTree->topLevelItem(index)->data(0, Qt::UserRole).toString().toLongLong() == itemId) {
					itemTree->setCurrentItem(itemTree->topLevelItem(index)); break;
				}
			refreshSourceChips();
		});
	}
	layout->addItem(new QSpacerItem(0, 0, QSizePolicy::Minimum, QSizePolicy::Expanding));
}

void PulseMotionEngine::editDraft(const QString &operation)
{
	if (!draftScene) return;
	if ((operation == "undo" && pairedSwapState == 1) || (operation == "redo" && pairedSwapState == 2)) {
		const QString activeCanvas = draftContainer;
		for (const QString &canvas : pairedSwapCanvases) {
			activateDraft(canvas);
			auto &from = operation == "undo" ? undoStates : redoStates;
			auto &to = operation == "undo" ? redoStates : undoStates;
			if (from.empty()) { pairedSwapState = 0; break; }
			to.push_back(draftSnapshot());
			const QJsonArray snapshot = from.back(); from.pop_back();
			applyDraftSnapshot(snapshot);
		}
		activateDraft(activeCanvas);
		if (pairedSwapState) pairedSwapState = operation == "undo" ? 2 : 1;
		refreshDraftRows(); syncVisualCanvas();
		return;
	}
	if (operation == "undo" || operation == "redo") {
		pairedSwapState = 0;
		auto &from = operation == "undo" ? undoStates : redoStates;
		auto &to = operation == "undo" ? redoStates : undoStates;
		if (from.empty()) return;
		previewTimer.stop(); previewScene = nullptr;
		if (previewProgress) { const QSignalBlocker blocker(previewProgress); previewProgress->setValue(100); }
		to.push_back(draftSnapshot());
		const QJsonArray value = from.back(); from.pop_back();
		applyDraftSnapshot(value);
	} else {
		OBSSceneItem item = draftItem(visualSelectedItem);
		if (!item) { setStatus("Select a source in the canvas or source list first.", true); return; }
		rememberDraft();
		includeDraftItem(visualSelectedItem);
		Transform value = capture(item);
		if (operation == "visibility") value.visible = !value.visible;
		else if (operation == "lock") value.locked = !value.locked;
		else if (operation == "front") value.order = int(draftIds.size()) - 1;
		else if (operation == "back") value.order = 0;
		else if (operation == "larger" || operation == "smaller") {
			const float factor = operation == "larger" ? 1.1f : 1.0f / 1.1f;
			if (value.boundsType == OBS_BOUNDS_NONE) { value.scale.x *= factor; value.scale.y *= factor; }
			else { value.bounds.x *= factor; value.bounds.y *= factor; }
		} else {
			const float width = float(obs_source_get_width(obs_scene_get_source(draftScene)));
			const float height = float(obs_source_get_height(obs_scene_get_source(draftScene)));
			value.rotation = 0; value.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
			value.boundsType = OBS_BOUNDS_SCALE_INNER; value.boundsAlignment = 0;
			value.visible = true;
			if (operation == "fill" || operation == "cover") {
				value.pos = {0, 0}; value.bounds = {width, height};
				if (operation == "cover") value.boundsType = OBS_BOUNDS_SCALE_OUTER;
			}
			if (operation == "left") { value.pos = {0, 0}; value.bounds = {width / 2, height}; }
			if (operation == "right") { value.pos = {width / 2, 0}; value.bounds = {width / 2, height}; }
			if (operation == "corner") { value.pos = {width * .68f, height * .03f}; value.bounds = {width * .29f, height * .29f}; }
			if (operation == "overlay") {
				value.pos = {0, 0}; value.scale = {1, 1}; value.crop = {};
				value.boundsType = OBS_BOUNDS_NONE; value.locked = true;
			}
		}
		apply(item, value, true);
	}
	refreshDraftRows(); refreshSummary();
}

void PulseMotionEngine::refreshPreviewChoices()
{
	if (!previewFromLook) return;
	const QSignalBlocker blocker(previewFromLook);
	previewFromLook->clear();
	previewFromLook->addItem("Current scene state", QString());
	const QJsonObject selected = actionByIdentity(editingId);
	const QString savedStage = selected.value("stage").toString();
	const QString stage = !savedStage.isEmpty() ? savedStage : (stageField ? stageField->currentData().toString() : QString());
	const QString container = mainContainer.isEmpty() ? selected.value("container").toString() : mainContainer;
	for (const QJsonValue &value : actions) {
		const QJsonObject candidate = value.toObject();
		if (candidate.value("kind").toString() != "layout" || candidate.value("draft").toBool() ||
			candidate.value("id").toString() == editingId || candidate.value("stage").toString() != stage ||
			candidate.value("container").toString() != container ||
			candidate.value("collection").toString() != selected.value("collection").toString()) continue;
		previewFromLook->addItem(candidate.value("name").toString(), candidate.value("id").toString());
	}
	// A saved starting look makes the preview useful even when the programme
	// already has the selected destination framing.
	previewFromLook->setCurrentIndex(previewFromLook->count() > 1 ? 1 : 0);
	if (previewExplanation) {
		previewExplanation->setText("A Look saves where sources end up. On the same Stage, applying it animates from the current placement. "
			"Switching Stages uses that Stage's fade, cut or stinger and reveals the Look already arranged. "
			"Choose a starting Look below to rehearse source movement without changing the live output.");
	}
}

PulseMotionEngine::Transform PulseMotionEngine::savedTransformForSource(const QJsonObject &saved, obs_source_t *source)
{
	Transform result = deserialize(saved.value("transform").toObject());
	if (!source) return result;
	const int oldWidth = saved.value("sourceWidth").toInt();
	const int oldHeight = saved.value("sourceHeight").toInt();
	const int newWidth = int(obs_source_get_width(source));
	const int newHeight = int(obs_source_get_height(source));
	if (oldWidth > 0 && oldHeight > 0 && newWidth > 0 && newHeight > 0 &&
		(oldWidth != newWidth || oldHeight != newHeight)) {
		if (result.boundsType == OBS_BOUNDS_NONE) {
			result.scale.x *= float(oldWidth) / float(newWidth);
			result.scale.y *= float(oldHeight) / float(newHeight);
		}
		result.crop.left = int(std::lround(result.crop.left * double(newWidth) / oldWidth));
		result.crop.right = int(std::lround(result.crop.right * double(newWidth) / oldWidth));
		result.crop.top = int(std::lround(result.crop.top * double(newHeight) / oldHeight));
		result.crop.bottom = int(std::lround(result.crop.bottom * double(newHeight) / oldHeight));
	}
	return result;
}

bool PulseMotionEngine::previewStartTransform(const QString &container, obs_sceneitem_t *item, qint64 itemId, Transform &from) const
{
	if (!previewFromLook || !item) return false;
	const QString startId = previewFromLook->currentData().toString();
	if (startId.isEmpty()) return false;
	const QJsonObject start = actionByIdentity(startId);
	obs_source_t *source = obs_sceneitem_get_source(item);
	if (!source) return false;
	const QString uuid = QString::fromUtf8(obs_source_get_uuid(source));
	const QString name = QString::fromUtf8(obs_source_get_name(source));
	QJsonObject best;
	int bestScore = -1;
	for (const QJsonValue &value : start.value("items").toArray()) {
		const QJsonObject saved = value.toObject();
		if (saved.value("container").toString(start.value("container").toString()) != container) continue;
		const QString savedUuid = saved.value("sourceUuid").toString();
		if ((!savedUuid.isEmpty() && savedUuid != uuid) ||
			(savedUuid.isEmpty() && saved.value("source").toString() != name) ||
			!saved.value("transform").isObject()) continue;
		const int score = saved.value("itemId").toString().toLongLong() == itemId ? 2 : 1;
		if (score > bestScore) { best = saved; bestScore = score; }
	}
	if (bestScore < 0) return false;
	from = savedTransformForSource(best, source);
	return true;
}

void PulseMotionEngine::previewDraft(int progress)
{
	if (!draftScene || !kindField || kindField->currentData().toString() != "layout") return;
	if (progress >= 100) { previewScene = nullptr; pairedPreviews.clear(); syncVisualCanvas(); return; }
	if (!previewScene) {
		pairedPreviews.clear();
		OBSSceneAutoRelease copy = obs_scene_duplicate(draftScene, "Motion transition preview", OBS_SCENE_DUP_PRIVATE_REFS);
		previewScene = copy;
		previewIds.clear();
		const auto draft = motionItems(draftScene), preview = motionItems(previewScene);
		for (size_t i = 0; i < std::min(draft.size(), preview.size()); ++i)
			previewIds.insert(obs_sceneitem_get_id(draft[i]), obs_sceneitem_get_id(preview[i]));
		for (auto it = parkedDrafts.cbegin(); it != parkedDrafts.cend(); ++it) {
			if (it.key() == draftContainer || !it->scene) continue;
			ParkedDraft paired;
			OBSSceneAutoRelease copy = obs_scene_duplicate(it->scene, "Motion paired transition preview", OBS_SCENE_DUP_PRIVATE_REFS);
			paired.scene = copy;
			if (!paired.scene) continue;
			const auto originals = motionItems(it->scene), copies = motionItems(paired.scene);
			for (size_t i = 0; i < std::min(originals.size(), copies.size()); ++i)
				paired.ids.insert(it->ids.key(obs_sceneitem_get_id(originals[i]), -1), obs_sceneitem_get_id(copies[i]));
			pairedPreviews.insert(it.key(), paired);
		}
	}
	Execution rehearsal;
	rehearsal.action = actionByIdentity(editingId);
	rehearsal.action.insert("kind", "layout");
	auto addPreviewTrack = [&](const QString &container, qint64 id, obs_sceneitem_t *target, obs_sceneitem_t *preview,
				   bool controlled) {
		if (!controlled || !target || !preview) return;
		obs_source_t *source = obs_sceneitem_get_source(target);
		const QString sourceName = QString::fromUtf8(obs_source_get_name(source));
		OBSSceneItem live = resolveItem(container, id, sourceName, false, QString::fromUtf8(obs_source_get_uuid(source)));
		if (!live) return;
		Track track;
		track.container = container;
		track.sourceName = sourceName;
		track.sourceUuid = QString::fromUtf8(obs_source_get_uuid(source));
		track.itemId = id;
		track.item = preview;
		track.from = capture(live);
		previewStartTransform(container, target, id, track.from);
		track.target = capture(target);
		track.graphic = motionGraphicSwitch(sourceName, source);
		rehearsal.tracks.push_back(track);
	};
	QSet<qint64> participating;
	if (itemTree) {
		for (int row = 0; row < itemTree->topLevelItemCount(); ++row) {
			const auto *entry = itemTree->topLevelItem(row);
			if (entry->checkState(0) == Qt::Checked)
				participating.insert(entry->data(0, Qt::UserRole).toString().toLongLong());
		}
	} else {
		// A preview prepared before the layer editor exists uses the saved selection.
		for (const auto &value : rehearsal.action.value("items").toArray()) {
			const auto row = value.toObject();
			if (row.value("container").toString(mainContainer) == draftContainer)
				participating.insert(row.value("itemId").toString().toLongLong());
		}
	}
	for (auto *target : motionItems(draftScene)) {
		const qint64 draftId = obs_sceneitem_get_id(target);
		const qint64 id = draftIds.key(draftId, -1);
		auto *preview = obs_scene_find_sceneitem_by_id(previewScene, previewIds.value(draftId, -1));
		addPreviewTrack(draftContainer, id, target, preview, participating.contains(id));
	}
	for (auto it = pairedPreviews.cbegin(); it != pairedPreviews.cend(); ++it) {
		const auto targetDraft = parkedDrafts.value(it.key());
		for (auto id = it->ids.cbegin(); id != it->ids.cend(); ++id) {
			auto *target = obs_scene_find_sceneitem_by_id(targetDraft.scene, targetDraft.ids.value(id.key(), -1));
			auto *preview = obs_scene_find_sceneitem_by_id(it->scene, id.value());
			addPreviewTrack(it.key(), id.key(), target, preview, targetDraft.controlled.contains(id.key()));
		}
	}
	// Reconstruct the starting stack on every scrub, including backwards seeks.
	// Only private preview items are changed; drafts and live scenes stay intact.
	std::stable_sort(rehearsal.tracks.begin(), rehearsal.tracks.end(), [](const Track &a, const Track &b) {
		return a.from.order < b.from.order;
	});
	for (Track &track : rehearsal.tracks) {
		const float width = float(obs_source_get_width(obs_scene_get_source(obs_sceneitem_get_scene(track.item))));
		const float height = float(obs_source_get_height(obs_scene_get_source(obs_sceneitem_get_scene(track.item))));
		Transform start = track.graphic ? track.from :
			(usesReflow(rehearsal.action) ? reflowFrame(track, 0.0, width, height) :
			 transitionFrame(track.from, track.target, 0.0, width));
		if (!track.graphic) {
			start.visible = track.from.visible || track.target.visible;
			if (!track.from.visible && track.target.visible) start.order = track.target.order;
		}
		track.baseline = start;
	}
	applyTracks(rehearsal.tracks, &Track::baseline);
	prepareCoveragePairs(rehearsal);
	applyMovementFrame(rehearsal, progress / 100.0);
	syncVisualCanvas();
}


void PulseMotionEngine::createStarterStage()
{
	QDialog dialog(editor);
	dialog.setWindowTitle("Create an animated stage");
	dialog.setMinimumWidth(480);
	auto *form = new QFormLayout(&dialog);
	auto *help = new QLabel("Choose existing sources for four reusable looks. A new scene will reference them; your existing scenes and source settings stay intact.");
	help->setWordWrap(true); form->addRow(help);
	auto *name = new QLineEdit("Animated Studio"); form->addRow("Stage scene name", name);
	QStringList sources;
	obs_enum_sources([](void *data, obs_source_t *source) {
		if ((obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO) && !obs_scene_from_source(source) && !obs_group_from_source(source))
			static_cast<QStringList *>(data)->append(QString::fromUtf8(obs_source_get_name(source)));
		return true;
	}, &sources);
	sources.sort(Qt::CaseInsensitive);
	std::vector<QComboBox *> roles;
	for (const auto &[label, hint] : std::vector<std::pair<QString, QString>>{
		{"Game / screen", "Game Capture"}, {"Face camera", "second facecam"},
		{"Printer / focus camera", "FullScreen Printer"}, {"BRB graphic / video", "brb scene"}}) {
		auto *choice = new QComboBox;
		choice->addItem("— Not used —", "");
		for (const QString &source : sources) choice->addItem(source, source);
		const int match = choice->findData(hint);
		if (match >= 0) choice->setCurrentIndex(match);
		form->addRow(label, choice); roles.push_back(choice);
	}
	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	buttons->button(QDialogButtonBox::Ok)->setText("Create four looks");
	form->addRow(buttons);
	connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	if (dialog.exec() != QDialog::Accepted) return;
	const QString sceneName = name->text().trimmed();
	OBSSourceAutoRelease existing = obs_get_source_by_name(sceneName.toUtf8().constData());
	if (sceneName.isEmpty() || existing) { setStatus("Choose an unused scene name; existing scenes were not changed.", true); return; }
	std::vector<OBSSource> chosen;
	for (auto *role : roles) {
		const QString sourceName = role->currentData().toString();
		OBSSourceAutoRelease source = sourceName.isEmpty() ? nullptr : obs_get_source_by_name(sourceName.toUtf8().constData());
		if (!sourceName.isEmpty() && !source) { setStatus("A selected source is no longer available.", true); return; }
		chosen.emplace_back(source);
	}
	if (std::none_of(chosen.begin(), chosen.end(), [](const auto &source) { return bool(source); })) {
		setStatus("Choose at least one source for the stage.", true); return;
	}
	OBSSceneAutoRelease scene = obs_scene_create(sceneName.toUtf8().constData());
	if (!scene) { setStatus("Could not create the stage scene.", true); return; }
	const float width = float(obs_source_get_width(obs_scene_get_source(scene)));
	const float height = float(obs_source_get_height(obs_scene_get_source(scene)));
	std::vector<OBSSceneItem> items;
	for (int i = 0; i < 4; ++i) {
		OBSSceneItem item = chosen[i] ? OBSSceneItem(obs_scene_add(scene, chosen[i])) : OBSSceneItem{};
		items.push_back(item);
		if (!item) continue;
		Transform t = capture(item);
		t.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP; t.boundsType = OBS_BOUNDS_SCALE_INNER;
		t.bounds = {width, height}; t.pos = {0, 0}; t.visible = i == 0 || i == 1;
		if (i == 1) { t.pos = {width * .68f, height * .65f}; t.bounds = {width * .3f, height * .3f}; }
		apply(item, t, true);
	}
	if (items[1]) obs_sceneitem_set_order(items[1], OBS_ORDER_MOVE_TOP);
	char *collection = obs_frontend_get_current_scene_collection();
	const QString collectionName = QString::fromUtf8(collection ? collection : ""); bfree(collection);
	QString firstId;
	for (int look = 0; look < 4; ++look) {
		const QString label = QStringList{"Game", "Chatting", "Printer", "BRB"}[look];
		QJsonArray targets;
		for (int role = 0; role < 4; ++role) {
			if (!items[role]) continue;
			Transform t = capture(items[role]);
			t.pos = {0, 0}; t.bounds = {width, height};
			t.visible = (look == 0 && (role == 0 || role == 1)) || (look == 1 && role == 1) ||
				(look == 2 && (role == 2 || role == 1)) || (look == 3 && role == 3);
			if ((look == 0 || look == 2) && role == 1) { t.pos = {width * .68f, height * .65f}; t.bounds = {width * .3f, height * .3f}; }
			targets.append(QJsonObject{{"container", sceneName}, {"itemId", QString::number(obs_sceneitem_get_id(items[role]))},
				{"source", QString::fromUtf8(obs_source_get_name(chosen[role]))}, {"transform", serialize(t)}});
		}
		const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
		if (firstId.isEmpty()) firstId = id;
		actions.append(QJsonObject{{"version", 1}, {"id", id}, {"name", sceneName + " · " + label}, {"kind", "layout"},
			{"collection", collectionName}, {"container", sceneName}, {"policy", "current"}, {"activateScene", true},
			{"durationMs", PulseShow::DefaultMovementDurationMs}, {"restore", false}, {"items", targets}, {"summary", "Animate " + sceneName + " into its " + label + " look."}});
	}
	obs_frontend_save();
	if (!save()) return;
	editingId = firstId;
	refreshEditor();
	loadActionIntoEditor(actionByIdentity(firstId));
	emitEvent("motion_catalogue_changed");
	setStatus("Created Game, Chatting, Printer and BRB looks. Preview here, or run them from Lumia. Existing scenes are unchanged.");
}

void PulseMotionEngine::openReferenceWizard()
{
	struct Choice { QString name; QString uuid; QString type; };
	QList<Choice> available;
	obs_enum_sources([](void *opaque, obs_source_t *source) {
		if (obs_scene_from_source(source) || obs_group_from_source(source) ||
			!(obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO)) return true;
		static_cast<QList<Choice> *>(opaque)->append({QString::fromUtf8(obs_source_get_name(source)),
			QString::fromUtf8(obs_source_get_uuid(source)), QString::fromUtf8(obs_source_get_id(source))});
		return true;
	}, &available);
	std::sort(available.begin(), available.end(), [](const Choice &a, const Choice &b) {
		return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
	});

	QWizard wizard(editor);
	wizard.setWindowTitle("Build my show · Pulse Weaver");
	wizard.setWizardStyle(QWizard::ModernStyle);
	wizard.setOption(QWizard::NoBackButtonOnStartPage);
	wizard.resize(850, 680);
	auto makePage = [&wizard](const QString &title, const QString &subtitle) {
		auto *page = new QWizardPage(&wizard);
		page->setTitle(title);
		page->setSubTitle(subtitle);
		page->setLayout(new QVBoxLayout);
		wizard.addPage(page);
		return page;
	};
	struct StartingPage final : QWizardPage {
		using QWizardPage::QWizardPage;
		QCheckBox *reference = nullptr;
		int reviewId = -1;
		int nextId() const override { return reference && reference->isChecked() ? reviewId : QWizardPage::nextId(); }
	};
	auto *purpose = new StartingPage(&wizard);
	purpose->setTitle("What belongs in your show?");
	purpose->setSubTitle("Build fresh layouts or use existing Stage compositions as a starting point.");
	purpose->setLayout(new QVBoxLayout);
	wizard.addPage(purpose);
	auto *showName = new QLineEdit("My Show", purpose);
	showName->setPlaceholderText("Name this show");
	purpose->layout()->addWidget(new QLabel("Show name", purpose));
	purpose->layout()->addWidget(showName);
	const QString stagesPath = QDir(QFileInfo(storagePath).absolutePath()).absoluteFilePath("../../pulseweaver-stages.json");
	QFile existingStagesFile(stagesPath);
	QJsonArray referenceStages;
	if (existingStagesFile.open(QIODevice::ReadOnly))
		referenceStages = QJsonDocument::fromJson(existingStagesFile.readAll()).array();
	existingStagesFile.close();
	auto *useReference = new QCheckBox("Use existing Stage compositions", purpose);
	useReference->setAccessibleName("Use existing Stage compositions");
	useReference->setEnabled(!referenceStages.isEmpty());
	useReference->setChecked(!referenceStages.isEmpty());
	purpose->reference = useReference;
	purpose->layout()->addWidget(useReference);
	auto *referenceHelp = new QLabel("Create a separate editable show with the reference's layers, saved looks, camera crops, sound routing and transitions. Landscape and portrait keep their own framing. Sources are reused; editing a new look does not reposition the reference look.", purpose);
	referenceHelp->setWordWrap(true);
	purpose->layout()->addWidget(referenceHelp);
	connect(useReference, &QCheckBox::toggled, referenceHelp, &QWidget::setVisible);
	referenceHelp->setVisible(useReference->isChecked());
	QMap<QString, QCheckBox *> enabledStages;
	QMap<QString, QComboBox *> stageReferences;
	for (const auto &entry : std::vector<std::pair<QString, QString>>{{"Starting", "Starting"},
		{"Hangout", "Hangout / conversation"}, {"Gameplay", "Gameplay / activity"},
		{"Intermission", "BRB / Ending"}, {"Celebration", "Raid / shoutout"}}) {
		auto *check = new QCheckBox(entry.second, purpose);
		check->setChecked(true);
		auto *row = new QWidget(purpose);
		auto *rowLayout = new QHBoxLayout(row);
		rowLayout->setContentsMargins(0, 0, 0, 0);
		rowLayout->addWidget(check);
		auto *reference = new QComboBox(row);
		reference->setAccessibleName(entry.first + " reference Stage");
		reference->addItem("Choose a reference Stage", QString());
		for (const QJsonValue &value : referenceStages) {
			const QJsonObject stage = value.toObject();
			const QString name = stage.value("name").toString();
			OBSSourceAutoRelease horizontal = motionSource(stage.value("horizontal").toString());
			OBSSourceAutoRelease portrait = motionSource(stage.value("vertical").toString());
			if (!horizontal || !portrait || !obs_scene_from_source(horizontal) || !obs_scene_from_source(portrait)) continue;
			reference->addItem(name, name);
			if (name.endsWith(entry.first, Qt::CaseInsensitive) && reference->currentIndex() == 0)
				reference->setCurrentIndex(reference->count() - 1);
		}
		rowLayout->addWidget(reference, 1);
		reference->setVisible(useReference->isChecked());
		connect(useReference, &QCheckBox::toggled, reference, &QWidget::setVisible);
		connect(check, &QCheckBox::toggled, reference, &QWidget::setEnabled);
		purpose->layout()->addWidget(row);
		stageReferences.insert(entry.first, reference);
		enabledStages.insert(entry.first, check);
	}
	static_cast<QVBoxLayout *>(purpose->layout())->addStretch();

	QMap<QString, QComboBox *> roles;
	QMap<QString, QJsonObject> plannedSources;
	QMap<QString, QComboBox *> framingChoices;
	auto addRole = [this, &available, &roles, &plannedSources, showName](QWizardPage *page, QFormLayout *form,
		const QString &key, const QString &label, const QStringList &hints = {}) {
		const bool graphic = key == "starting" || key == "brb" || key == "ending" || key == "celebration";
		auto *combo = new QComboBox(page);
		combo->setAccessibleName(label);
		combo->addItem("I don't use this", QString());
		int preferred = 0;
		int preferredScore = 0;
		for (const Choice &choice : available) {
			if (key == "game" && choice.type != "game_capture") continue;
			if (key == "desktop" && choice.type != "monitor_capture" && choice.type != "display_capture" &&
				choice.type != "window_capture") continue;
			combo->addItem(choice.name, choice.uuid);
			int score = 0;
			for (int hint = 0; hint < hints.size(); ++hint)
				if (choice.name.contains(hints.at(hint), Qt::CaseInsensitive) || choice.type == hints.at(hint))
					score = std::max(score, 100 - hint * 16);
			if (key == "camera" && (choice.name.contains("alert", Qt::CaseInsensitive) ||
				choice.name.contains("pixel", Qt::CaseInsensitive))) score = 0;
			if (key == "landscapeChat" && (choice.name.contains("vert", Qt::CaseInsensitive) ||
				choice.name.contains("portrait", Qt::CaseInsensitive))) score = 0;
			if (score > preferredScore) { preferredScore = score; preferred = combo->count() - 1; }
		}
		combo->setCurrentIndex(preferred);
		if (graphic && !preferred) {
			const QString name = showName->text().trimmed() + " · " + label;
			plannedSources.insert(key, {{"role", key}, {"name", name}, {"kind", "builtin_graphic"}, {"auto", true}});
			combo->addItem("Create: " + name, "new:" + key);
			combo->setCurrentIndex(combo->count() - 1);
		}
		auto *roleLabel = new QLabel(label, page);
		roleLabel->setStyleSheet("color: #b9c8e8;");
		roleLabel->setBuddy(combo);
		auto *row = new QWidget(page);
		auto *rowLayout = new QHBoxLayout(row);
		rowLayout->setContentsMargins(0, 0, 0, 0);
		rowLayout->addWidget(combo, 1);
		auto *create = new QPushButton("Create new…", row);
		rowLayout->addWidget(create);
		form->addRow(roleLabel, row);
		roles.insert(key, combo);
		QObject::connect(create, &QPushButton::clicked, page, [this, combo, key, label, page, showName, graphic, &plannedSources, &available, &roles] {
			QDialog dialog(page);
			dialog.setWindowTitle("Create " + label.toLower());
			auto *layout = new QVBoxLayout(&dialog);
			auto *form = new QFormLayout;
			layout->addLayout(form);
			auto *name = new QLineEdit(showName->text().trimmed() + " · " + label, &dialog);
			form->addRow("Source name", name);
			auto *kind = new QComboBox(&dialog);
			if (key == "camera" || key == "secondary" || key == "alertCamera") {
				kind->addItem("Video capture device", "dshow_input");
				kind->addItem("Window capture", "window_capture");
			} else if (key == "game") kind->addItem("Game Capture", "game_capture");
			else if (key == "desktop") kind->addItem("Display capture", "monitor_capture");
			else if (graphic) {
				kind->addItem("Pulse Weaver title graphic", "builtin_graphic");
				kind->addItem("Browser overlay URL", "browser_source");
			} else kind->addItem("Browser overlay URL", "browser_source");
			form->addRow("Source type", kind);
			auto *target = new QComboBox(&dialog);
			form->addRow("Device or window", target);
			auto *url = new QLineEdit(&dialog);
			url->setPlaceholderText("https://…");
			form->addRow("Overlay URL", url);
			auto refresh = [kind, target, url, form] {
				const QString sourceKind = kind->currentData().toString();
				const bool browser = sourceKind == "browser_source";
				url->setVisible(browser);
				form->labelForField(url)->setVisible(browser);
				const bool needsTarget = sourceKind == "dshow_input" || sourceKind == "monitor_capture" ||
					sourceKind == "window_capture" || sourceKind == "game_capture";
				target->setVisible(needsTarget);
				form->labelForField(target)->setVisible(needsTarget);
				target->clear();
				if (!needsTarget) return;
				if (sourceKind == "game_capture") target->addItem("Any fullscreen game (choose a window later in Show)", QString());
				obs_properties_t *properties = obs_get_source_properties(sourceKind.toUtf8().constData());
				if (!properties) return;
				const char *property = sourceKind == "dshow_input" ? "video_device_id" :
					sourceKind == "monitor_capture" ? "monitor_id" : "window";
				obs_property_t *list = obs_properties_get(properties, property);
				const bool legacyMonitor = sourceKind == "monitor_capture" && !list;
				if (legacyMonitor) list = obs_properties_get(properties, "monitor");
				if (list) for (size_t i = 0; i < obs_property_list_item_count(list); ++i) {
					if (obs_property_list_item_disabled(list, i)) continue;
					const QString value = legacyMonitor ? QString::number(obs_property_list_item_int(list, i)) :
						QString::fromUtf8(obs_property_list_item_string(list, i));
					if (!value.isEmpty()) target->addItem(QString::fromUtf8(obs_property_list_item_name(list, i)), value);
				}
				obs_properties_destroy(properties);
			};
			QObject::connect(kind, QOverload<int>::of(&QComboBox::currentIndexChanged), &dialog, [refresh](int) { refresh(); });
			refresh();
			auto *help = new QLabel("The source will be created when you finish the wizard. You can fine-tune it later in Camera / Sources.", &dialog);
			help->setWordWrap(true);
			layout->addWidget(help);
			auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
			layout->addWidget(buttons);
			QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
			QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
				const QString sourceName = name->text().trimmed();
				if (sourceName.isEmpty()) { QMessageBox::warning(&dialog, "Name needed", "Enter a source name."); return; }
				OBSSourceAutoRelease existing = obs_get_source_by_name(sourceName.toUtf8().constData());
				if (existing || std::any_of(available.begin(), available.end(), [&](const Choice &item) { return item.name == sourceName; }) ||
					std::any_of(plannedSources.begin(), plannedSources.end(), [&](const QJsonObject &item) { return item.value("name").toString() == sourceName && item.value("role").toString() != key; })) {
					QMessageBox::warning(&dialog, "Name in use", "Choose a unique source name."); return;
				}
				const QString sourceKind = kind->currentData().toString();
				const QUrl overlayUrl(url->text().trimmed());
				if (sourceKind == "browser_source" && (!overlayUrl.isValid() ||
					(overlayUrl.scheme() != "https" && overlayUrl.scheme() != "http"))) {
					QMessageBox::warning(&dialog, "URL needed", "Enter a complete https:// or http:// overlay URL."); return;
				}
				if (sourceKind != "browser_source" && sourceKind != "builtin_graphic" && sourceKind != "game_capture" && target->currentData().toString().isEmpty()) {
					QMessageBox::warning(&dialog, "Device needed", "Choose a device or window, or connect one and reopen this step."); return;
				}
				plannedSources.insert(key, {{"role", key}, {"name", sourceName}, {"kind", sourceKind},
					{"target", target->currentData().toString()}, {"url", url->text().trimmed()}});
				const int old = combo->findData("new:" + key);
				if (old >= 0) combo->removeItem(old);
				combo->addItem("Create: " + sourceName, "new:" + key);
				combo->setCurrentIndex(combo->count() - 1);
				if (key == "camera" || key == "secondary" || key == "alertCamera")
					for (const QString &other : {QString("camera"), QString("secondary"), QString("alertCamera")}) {
						if (other == key || !roles.contains(other)) continue;
						QComboBox *choice = roles.value(other);
						if (choice->findData("new:" + key) < 0)
							choice->addItem("Reuse new: " + sourceName, "new:" + key);
					}
				dialog.accept();
			});
			dialog.exec();
		});
	};
	auto *content = makePage("Assign your sources", "Use an existing source or create a new one for each role. Sources are reused across looks.");
	auto *contentForm = new QFormLayout;
	content->layout()->addItem(contentForm);
	addRole(content, contentForm, "camera", "Main camera", {"facecam", "webcam", "camera"});
	addRole(content, contentForm, "secondary", "Secondary focus", {"printer", "desk"});
	addRole(content, contentForm, "alertCamera", "Alert / pixel-board camera", {"pixel", "alert cam"});
	addRole(content, contentForm, "game", "Game capture", {"game_capture"});
	addRole(content, contentForm, "desktop", "Desktop / screen", {"monitor_capture", "display_capture", "main screen"});
	for (const QString &role : {QString("camera"), QString("secondary"), QString("alertCamera")}) {
		auto *framing = new QComboBox(content);
		framing->setAccessibleName(roles.value(role)->accessibleName() + " existing framing");
		framing->setToolTip("Reuse a crop and rotation from an existing scene item, then position it in the new layout.");
		contentForm->addRow(roles.value(role)->accessibleName() + " framing", framing);
		framingChoices.insert(role, framing);
		auto refresh = [this, role, framing, &roles] {
			framing->clear();
			framing->addItem("Use full camera frame", QJsonObject{});
			const QString uuid = roles.value(role)->currentData().toString();
			if (uuid.isEmpty() || uuid.startsWith("new:")) return;
			struct Inventory { QString uuid; QString scene; QComboBox *choices; } inventory{uuid, {}, framing};
			obs_enum_scenes([](void *opaque, obs_source_t *owner) {
				auto &inventory = *static_cast<Inventory *>(opaque);
				inventory.scene = QString::fromUtf8(obs_source_get_name(owner));
				obs_scene_t *scene = obs_scene_from_source(owner);
				if (!scene) return true;
				obs_scene_enum_items(scene, [](obs_scene_t *, obs_sceneitem_t *item, void *opaque) {
					auto &inventory = *static_cast<Inventory *>(opaque);
					obs_source_t *source = obs_sceneitem_get_source(item);
					if (source && inventory.uuid == QString::fromUtf8(obs_source_get_uuid(source))) {
						const Transform frame = PulseMotionEngine::capture(item);
						const bool cropped = frame.crop.left || frame.crop.right || frame.crop.top || frame.crop.bottom;
						inventory.choices->addItem("Use “" + inventory.scene + "”" + (cropped ? " · cropped" : ""), PulseMotionEngine::serialize(frame));
						if (cropped && inventory.choices->currentIndex() == 0)
							inventory.choices->setCurrentIndex(inventory.choices->count() - 1);
					}
					return true;
				}, &inventory);
				return true;
			}, &inventory);
		};
		connect(roles.value(role), &QComboBox::currentIndexChanged, framing, [refresh](int) { refresh(); });
		refresh();
	}
	static_cast<QVBoxLayout *>(content->layout())->addStretch();

	auto *overlays = makePage("Add graphics and overlays", "Chat and alert sources controlled by another app keep their full-canvas framing.");
	auto *overlayForm = new QFormLayout;
	overlays->layout()->addItem(overlayForm);
	addRole(overlays, overlayForm, "landscapeChat", "Landscape chat", {"Chatty", "chat"});
	addRole(overlays, overlayForm, "portraitChat", "Portrait chat", {"vert chatty", "portrait chat"});
	addRole(overlays, overlayForm, "alerts", "Alerts", {"alert"});
	addRole(overlays, overlayForm, "captions", "Captions", {"caption"});
	addRole(overlays, overlayForm, "starting", "Starting overlay", {"starting", "startiing"});
	addRole(overlays, overlayForm, "brb", "BRB overlay", {"brb"});
	addRole(overlays, overlayForm, "ending", "Ending overlay", {"ended", "ending"});
	addRole(overlays, overlayForm, "celebration", "Celebration overlay", {"shout", "raid"});
	connect(showName, &QLineEdit::textChanged, &wizard, [&plannedSources, &roles](const QString &value) {
		for (auto it = plannedSources.begin(); it != plannedSources.end(); ++it) {
			QJsonObject spec = it.value();
			if (!spec.value("auto").toBool()) continue;
			const QString role = it.key();
			const QString name = value.trimmed() + " · " + roles.value(role)->accessibleName();
			spec.insert("name", name);
			it.value() = spec;
			const int row = roles.value(role)->findData("new:" + role);
			if (row >= 0) roles.value(role)->setItemText(row, "Create: " + name);
		}
	});
	static_cast<QVBoxLayout *>(overlays->layout())->addStretch();

	auto *sound = makePage("Set up sound", "Choose desktop and microphone devices, then optionally route a separate music source away from YouTube and Kick.");
	auto *soundForm = new QFormLayout;
	sound->layout()->addItem(soundForm);
	QMap<int, QComboBox *> audioChoices;
	for (const auto &[channel, label, sourceId] : std::vector<std::tuple<int, QString, QString>>{
		{1, "Desktop audio", "wasapi_output_capture"}, {3, "Microphone", "wasapi_input_capture"}}) {
		auto *choice = new QComboBox(sound);
		choice->addItem("Keep current device", QString());
		choice->addItem("Disabled", "disabled");
		obs_properties_t *properties = obs_get_source_properties(sourceId.toUtf8().constData());
		obs_property_t *devices = properties ? obs_properties_get(properties, "device_id") : nullptr;
		if (devices) for (size_t i = 0; i < obs_property_list_item_count(devices); ++i) {
			const char *name = obs_property_list_item_name(devices, i);
			const char *id = obs_property_list_item_string(devices, i);
			if (name && id) choice->addItem(QString::fromUtf8(name), QString::fromUtf8(id));
		}
		if (properties) obs_properties_destroy(properties);
		soundForm->addRow(label, choice);
		audioChoices.insert(channel, choice);
	}
	auto *audioHelp = new QLabel("Keep current device preserves an existing scene collection. On a fresh setup, choose your actual desktop and microphone devices here. Additional devices are available in Settings → Sound and recording.", sound);
	audioHelp->setWordWrap(true);
	sound->layout()->addWidget(audioHelp);
	auto *musicSource = new QComboBox(sound);
	musicSource->setAccessibleName("Music source excluded from YouTube and Kick");
	musicSource->addItem("No dedicated music source", QString());
	obs_enum_sources([](void *opaque, obs_source_t *source) {
		if (obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO)
			static_cast<QComboBox *>(opaque)->addItem(QString::fromUtf8(obs_source_get_name(source)),
				QString::fromUtf8(obs_source_get_uuid(source)));
		return true;
	}, musicSource);
	soundForm->addRow("Music audio source", musicSource);
	auto *excludeMusic = new QCheckBox("Keep this source off YouTube and Kick", sound);
	excludeMusic->setChecked(true);
	soundForm->addRow(excludeMusic);
	auto *musicHelp = new QLabel("Twitch routing and its VOD track stay as configured. Use a dedicated audio source: excluding a source also excludes its video if that source is used for the picture.", sound);
	musicHelp->setWordWrap(true);
	sound->layout()->addWidget(musicHelp);
	static_cast<QVBoxLayout *>(sound->layout())->addStretch();

	auto *composition = makePage("Choose a starting layout", "You can refine each source on both canvases after the show is created.");
	auto *styles = new QListWidget(composition);
	styles->setViewMode(QListView::IconMode);
	styles->setFlow(QListView::LeftToRight);
	styles->setResizeMode(QListView::Adjust);
	styles->setSpacing(12);
	styles->setIconSize(QSize(206, 112));
	styles->setMaximumHeight(185);
	for (const auto &style : std::vector<std::pair<QString, QString>>{{"corner", "Main + corner"},
		{"split", "Side by side"}, {"full", "Fullscreen focus"}}) {
		QPixmap diagram(206, 112);
		diagram.fill(QColor(10, 14, 27));
		QPainter painter(&diagram);
		painter.setPen(QPen(QColor(55, 210, 240), 2));
		if (style.first == "split") {
			painter.fillRect(QRect(8, 10, 92, 92), QColor(24, 80, 105));
			painter.fillRect(QRect(106, 10, 92, 92), QColor(78, 44, 105));
			painter.drawRect(QRect(8, 10, 92, 92)); painter.drawRect(QRect(106, 10, 92, 92));
		} else {
			painter.fillRect(QRect(8, 10, 190, 92), QColor(24, 80, 105));
			painter.drawRect(QRect(8, 10, 190, 92));
			if (style.first == "corner") {
				painter.setPen(QPen(QColor(194, 112, 255), 2));
				painter.fillRect(QRect(139, 13, 56, 34), QColor(78, 44, 105));
				painter.drawRect(QRect(139, 13, 56, 34));
			}
		}
		painter.end();
		auto *card = new QListWidgetItem(QIcon(diagram), style.second, styles);
		card->setData(Qt::UserRole, style.first);
		card->setSizeHint(QSize(222, 145));
	}
	styles->setCurrentRow(0);
	composition->layout()->addWidget(styles);
	composition->layout()->addWidget(new QLabel("Portrait places the camera across the top and fills the lower area with the main content.", composition));
	auto *transition = new QComboBox(composition);
	transition->addItem("Fade", "fade");
	transition->addItem("Cut", "cut");
	obs_frontend_source_list transitionSources{};
	obs_frontend_get_transitions(&transitionSources);
	for (size_t index = 0; index < transitionSources.sources.num; ++index) {
		obs_source_t *source = transitionSources.sources.array[index];
		if (source && QString::fromUtf8(obs_source_get_id(source)) == "obs_stinger_transition")
			transition->addItem("Stinger · " + QString::fromUtf8(obs_source_get_name(source)),
				"stinger:" + QString::fromUtf8(obs_source_get_name(source)));
	}
	obs_frontend_source_list_free(&transitionSources);
	composition->layout()->addWidget(new QLabel("Transition between stages", composition));
	composition->layout()->addWidget(transition);
	static_cast<QVBoxLayout *>(composition->layout())->addStretch();

	auto *review = makePage("Review your show", "Creating the show adds new scenes and looks. Existing scenes stay available.");
	purpose->reviewId = wizard.pageIds().last();
	auto *reviewText = new QLabel(review);
	reviewText->setWordWrap(true);
	review->layout()->addWidget(reviewText);
	static_cast<QVBoxLayout *>(review->layout())->addStretch();
	connect(&wizard, &QWizard::currentIdChanged, &wizard, [&, review](int id) {
		if (id != wizard.pageIds().last()) return;
		QStringList stageNames;
		for (const QString &stage : {QString("Starting"), QString("Hangout"), QString("Gameplay"), QString("Intermission"), QString("Celebration")})
			if (enabledStages.value(stage)->isChecked()) stageNames.append(stage);
		QStringList assigned;
		for (auto it = roles.cbegin(); it != roles.cend(); ++it)
			if (!it.value()->currentData().toString().isEmpty()) assigned.append(it.value()->accessibleName() + ": " + it.value()->currentText());
		QStringList missing;
		if (useReference->isChecked()) {
			QStringList references;
			for (const QString &stage : stageNames) {
				const QString reference = stageReferences.value(stage)->currentData().toString();
				if (reference.isEmpty()) missing.append("Choose a reference for " + stage + ".");
				else references.append(stage + ": " + reference);
			}
			if (stageNames.isEmpty()) missing.append("Choose at least one Stage.");
			if (showName->text().trimmed().isEmpty()) missing.append("Name your show.");
			reviewText->setText("New show: " + showName->text().trimmed() + "\n\nReference compositions:\n" + references.join("\n") +
				"\n\nAll saved looks and layers are retained, with separate landscape and portrait framing. Stage transitions and sound exclusions are copied. Edit the new show in Control; use Run saved look live when ready." +
				(missing.isEmpty() ? QString() : "\n\nBefore creating:\n" + missing.join("\n")));
			QTimer::singleShot(0, &wizard, [&wizard, valid = missing.isEmpty()] {
				if (auto *finish = wizard.button(QWizard::FinishButton)) finish->setEnabled(valid);
			});
			return;
		}
		auto has = [&roles](const QString &role) { return !roles.value(role)->currentData().toString().isEmpty(); };
		if (stageNames.contains("Starting") && !has("starting") && !has("secondary") && !has("game") && !has("desktop"))
			missing.append("Starting needs an overlay or background source.");
		if (stageNames.contains("Hangout") && !has("camera") && !has("secondary") && !has("desktop"))
			missing.append("Hangout needs a camera or activity source.");
		if (stageNames.contains("Gameplay") && !has("game") && !has("desktop"))
			missing.append("Gameplay needs a game or screen capture.");
		if (stageNames.contains("Intermission") && !has("brb") && !has("ending") && !has("secondary") && !has("desktop"))
			missing.append("Intermission needs a BRB, Ending or background source.");
		if (stageNames.contains("Celebration") && !has("celebration") && !has("camera") && !has("secondary"))
			missing.append("Celebration needs an overlay, camera or activity source.");
		if (stageNames.isEmpty()) missing.append("Choose at least one stage.");
		if (showName->text().trimmed().isEmpty()) missing.append("Name your show.");
		reviewText->setText("Show: " + showName->text().trimmed() + "\n\nStages: " + stageNames.join(", ") +
			"\n\nAssigned sources:\n" + assigned.join("\n") +
			"\n\nLayout: " + (styles->currentItem() ? styles->currentItem()->text() : QString()) +
			"\nTransition: " + transition->currentText() +
			"\n\nBoth landscape and portrait looks will be saved for Control and Lumia." +
			(missing.isEmpty() ? QString() : "\n\nBefore creating:\n" + missing.join("\n")));
		QTimer::singleShot(0, &wizard, [&wizard, valid = missing.isEmpty()] {
			if (auto *finish = wizard.button(QWizard::FinishButton)) finish->setEnabled(valid);
		});
	});
	while (wizard.exec() == QDialog::Accepted) {
		QJsonObject roleIds;
		for (auto it = roles.cbegin(); it != roles.cend(); ++it)
			roleIds.insert(it.key(), it.value()->currentData().toString());
		QJsonArray chosenStages;
		for (const QString &stage : {QString("Starting"), QString("Hangout"), QString("Gameplay"), QString("Intermission"), QString("Celebration")})
			if (enabledStages.value(stage)->isChecked()) chosenStages.append(stage);
		// A disabled stage must not create, validate or reserve its default title.
		if (!chosenStages.contains("Starting")) roleIds.insert("starting", QString());
		if (!chosenStages.contains("Intermission")) {
			roleIds.insert("brb", QString()); roleIds.insert("ending", QString());
		}
		if (!chosenStages.contains("Celebration")) roleIds.insert("celebration", QString());
		QJsonObject sourceSpecs;
		for (auto it = plannedSources.cbegin(); it != plannedSources.cend(); ++it)
			if (std::any_of(roleIds.begin(), roleIds.end(), [&](const QJsonValue &value) { return value.toString() == "new:" + it.key(); }))
				sourceSpecs.insert(it.key(), it.value());
		QJsonObject framing;
		for (auto it = framingChoices.cbegin(); it != framingChoices.cend(); ++it)
			if (!it.value()->currentData().toJsonObject().isEmpty()) framing.insert(it.key(), it.value()->currentData().toJsonObject());
		QJsonObject selectedAudio;
		for (auto it = audioChoices.cbegin(); it != audioChoices.cend(); ++it)
			selectedAudio.insert(QString::number(it.key()), it.value()->currentData().toString());
		QJsonObject choices{{"name", showName->text().trimmed()}, {"roles", roleIds}, {"newSources", sourceSpecs}, {"stages", chosenStages},
			{"framing", framing}, {"musicSource", excludeMusic->isChecked() ? musicSource->currentData().toString() : QString()},
			{"audioDevices", selectedAudio},
			{"style", styles->currentItem() ? styles->currentItem()->data(Qt::UserRole).toString() : QString("corner")},
			{"transition", transition->currentData().toString()}};
		if (useReference->isChecked()) {
			QJsonObject references;
			for (const QJsonValue &stage : chosenStages)
				references.insert(stage.toString(), stageReferences.value(stage.toString())->currentData().toString());
			choices.insert("references", references);
		}
		const QJsonObject result = createGuidedShow(choices);
		setStatus(result.value("message").toString(), !result.value("ok").toBool());
		if (result.value("ok").toBool()) return;
		QMessageBox::warning(&wizard, "Show not created", result.value("message").toString() +
			"\n\nYour choices are still here. Correct the highlighted name or source and choose Finish again.");
	}
}

QJsonObject PulseMotionEngine::createReferencedShow(const QJsonObject &choices)
{
	if (obs_frontend_streaming_active() || obs_frontend_recording_active())
		return {{"ok", false}, {"message", "Stop streaming and recording before creating a show."}};
	bool busy = false;
	obs_enum_outputs([](void *opaque, obs_output_t *output) {
		if (obs_output_active(output)) *static_cast<bool *>(opaque) = true;
		return true;
	}, &busy);
	if (busy) return {{"ok", false}, {"message", "Stop all outputs before creating a show."}};
	const QString prefix = cleanName(choices.value("name").toString(), "My Show");
	const QJsonArray requested = choices.value("stages").toArray();
	const QJsonObject references = choices.value("references").toObject();
	const bool setupWizard = choices.value("schema").toInt() == 3;
	const QJsonObject selectedLooks = choices.value("selectedLooks").toObject();
	const QJsonObject sourceBindings = choices.value("sourceBindings").toObject();
	for (auto it = sourceBindings.begin(); it != sourceBindings.end(); ++it) {
		OBSSourceAutoRelease original = obs_get_source_by_uuid(it.key().toUtf8().constData());
		OBSSourceAutoRelease replacement = obs_get_source_by_uuid(it.value().toString().toUtf8().constData());
		if (!original || obs_scene_from_source(original) || obs_group_from_source(original) ||
		    !replacement || obs_scene_from_source(replacement) || obs_group_from_source(replacement) ||
		    !(obs_source_get_output_flags(replacement) & OBS_SOURCE_VIDEO) ||
		    QString::fromUtf8(obs_source_get_unversioned_id(original)) !=
		    QString::fromUtf8(obs_source_get_unversioned_id(replacement)))
			return {{"ok", false}, {"message", "A source assignment is missing or incompatible. Choose it again."}};
	}
	if (requested.isEmpty()) return {{"ok", false}, {"message", "Choose at least one Stage."}};
	const QString stagePath = QDir(QFileInfo(storagePath).absolutePath()).absoluteFilePath("../../pulseweaver-stages.json");
	QFile input(stagePath);
	if (!input.open(QIODevice::ReadOnly)) return {{"ok", false}, {"message", "Could not read the reference Stage catalogue."}};
	const QJsonDocument document = QJsonDocument::fromJson(input.readAll());
	input.close();
	if (!document.isArray()) return {{"ok", false}, {"message", "The reference Stage catalogue is invalid."}};
	QJsonArray stages = document.array();
	OBSCanvasAutoRelease verticalCanvas = obs_get_canvas_by_name("Pulse Weaver Vertical");
	if (!verticalCanvas) return {{"ok", false}, {"message", "Open Show and wait for the portrait canvas before creating the show."}};
	struct ReferencePlan {
		QString name;
		QJsonObject stage;
		OBSSource horizontal;
		OBSSource portrait;
		QJsonArray looks;
	};
	std::vector<ReferencePlan> plans;
	QSet<QString> reserved;
	const QString collection = motionCollection();
	for (const QJsonValue &value : requested) {
		const QString suffix = value.toString();
		if (!QStringList{"Starting", "Hangout", "Gameplay", "Chat", "Game", "Projects", "Intermission", "Celebration"}.contains(suffix))
			return {{"ok", false}, {"message", "Unknown Stage choice: " + suffix}};
		const QString name = prefix + " · " + suffix;
		if (reserved.contains(name)) return {{"ok", false}, {"message", "Each Stage can only be selected once."}};
		reserved.insert(name);
		OBSSourceAutoRelease occupied = motionSource(name);
		OBSSourceAutoRelease occupiedPortrait = motionSource(name + " · Portrait");
		if (occupied || occupiedPortrait)
			return {{"ok", false}, {"message", "A source or scene named “" + name + "” already exists. Choose another show name."}};
		QJsonObject reference;
		const QString referenceName = references.value(suffix).toString();
		for (const QJsonValue &entry : stages) {
			const QJsonObject stage = entry.toObject();
			if (stage.value("name").toString() == name)
				return {{"ok", false}, {"message", "A Stage named “" + name + "” already exists. Choose another show name."}};
			if (!referenceName.isEmpty() && stage.value("name").toString() == referenceName) reference = stage;
		}
		if (reference.isEmpty()) return {{"ok", false}, {"message", "Choose an existing reference Stage for " + suffix + "."}};
		OBSSourceAutoRelease horizontal = motionSource(reference.value("horizontal").toString());
		OBSSourceAutoRelease portrait = motionSource(reference.value("vertical").toString());
		if (!horizontal || !portrait || !obs_scene_from_source(horizontal) || !obs_scene_from_source(portrait))
			return {{"ok", false}, {"message", "The landscape or portrait scene for “" + referenceName + "” is missing."}};
		QJsonArray looks;
		const QJsonArray wanted = selectedLooks.value(suffix).toArray();
		QSet<QString> found;
		for (const QJsonValue &entry : actions) {
			const QJsonObject look = entry.toObject();
			if (look.value("kind").toString() == "layout" && !look.value("draft").toBool() &&
				look.value("container").toString() == reference.value("horizontal").toString() &&
				(look.value("collection").toString().isEmpty() || look.value("collection").toString() == collection))
			{
				if (!setupWizard || wanted.contains(look.value("id"))) {
					looks.append(look);
					found.insert(look.value("id").toString());
				}
			}
		}
		if (setupWizard && (wanted.isEmpty() || found.size() != wanted.size()))
			return {{"ok", false}, {"message", "Choose valid saved Looks for " + suffix + "."}};
		if (looks.isEmpty()) looks.append(QJsonObject{{"name", "Current composition"}, {"kind", "layout"},
			{"durationMs", PulseShow::DefaultMovementDurationMs}, {"items", QJsonArray{}}});
		plans.push_back({name, reference, OBSSource(horizontal), OBSSource(portrait), looks});
	}
	const QJsonArray oldActions = actions;
	std::vector<OBSSource> created;
	auto rollback = [&created] {
		for (auto it = created.rbegin(); it != created.rend(); ++it) obs_source_remove(*it);
	};
	auto fail = [&rollback](const QString &message) -> QJsonObject {
		rollback();
		return {{"ok", false}, {"message", message}};
	};
	QJsonArray newActions;
	QString firstId;
	// Source units are isolated from the reference; raw captures and business widgets
	// are reused. Selected Looks share one cloned unit per destination canvas.
	QMap<QString, OBSSource> units;
	QString cloneError;
	std::function<void(obs_sceneitem_t *, obs_sceneitem_t *)> copyItemSettings = [](obs_sceneitem_t *original, obs_sceneitem_t *copy) {
		obs_sceneitem_set_scale_filter(copy, obs_sceneitem_get_scale_filter(original));
		obs_sceneitem_set_blending_method(copy, obs_sceneitem_get_blending_method(original));
		obs_sceneitem_set_blending_mode(copy, obs_sceneitem_get_blending_mode(original));
		OBSDataAutoRelease from = obs_sceneitem_get_private_settings(original);
		OBSDataAutoRelease to = obs_sceneitem_get_private_settings(copy);
		obs_data_apply(to, from);
		for (bool show : {false, true}) {
			OBSSource transition = obs_sceneitem_get_transition(original, show);
			obs_sceneitem_set_transition(copy, show, transition);
			obs_sceneitem_set_transition_duration(copy, show, obs_sceneitem_get_transition_duration(original, show));
		}
	};
	QSet<QString> cloning;
	std::function<OBSSource(obs_source_t *, obs_canvas_t *)> assignedSource;
	assignedSource = [&](obs_source_t *source, obs_canvas_t *canvas) -> OBSSource {
		const QString uuid = QString::fromUtf8(obs_source_get_uuid(source));
		if (sourceBindings.contains(uuid)) {
			OBSSourceAutoRelease replacement = obs_get_source_by_uuid(sourceBindings.value(uuid).toString().toUtf8().constData());
			return OBSSource(replacement);
		}
		obs_scene_t *scene = obs_group_from_source(source);
		if (!scene) scene = obs_scene_from_source(source);
		if (!setupWizard || !scene) return OBSSource(source);
		const QString unitKey = uuid + "/" + QString::fromUtf8(obs_canvas_get_uuid(canvas));
		if (units.contains(unitKey)) return units.value(unitKey);
		if (cloning.contains(unitKey)) { cloneError = "A camera unit contains a circular scene reference."; return {}; }
		cloning.insert(unitKey);
		const QString unitName = prefix + " · Unit · " + QUuid::createUuid().toString(QUuid::WithoutBraces);
		OBSSceneAutoRelease copy = obs_canvas_scene_create(canvas, unitName.toUtf8().constData());
		if (!copy) { cloneError = "Could not create a camera unit."; return {}; }
		obs_source_t *unit = obs_scene_get_source(copy);
		created.emplace_back(unit);
		OBSDataAutoRelease settings = obs_data_create();
		obs_data_set_bool(settings, "custom_size", true);
		obs_data_set_int(settings, "cx", obs_source_get_width(source));
		obs_data_set_int(settings, "cy", obs_source_get_height(source));
		obs_source_update(unit, settings);
		obs_source_load(unit);
		obs_source_copy_filters(unit, source);
		OBSDataAutoRelease originalMeta = obs_source_get_private_settings(source);
		OBSDataAutoRelease metadata = obs_source_get_private_settings(unit);
		obs_data_apply(metadata, originalMeta);
		obs_data_set_bool(metadata, "pulseweaver.motion_graphic", motionGraphicSwitch(obs_source_get_name(source), source));
		struct UnitCopy { PulseMotionEngine *engine; obs_scene_t *scene; obs_canvas_t *canvas;
			std::function<OBSSource(obs_source_t *, obs_canvas_t *)> *assign; std::function<void(obs_sceneitem_t *, obs_sceneitem_t *)> *settings; bool ok = true; } context{this, copy, canvas, &assignedSource, &copyItemSettings};
		obs_scene_enum_items(scene, [](obs_scene_t *, obs_sceneitem_t *original, void *opaque) {
			auto &context = *static_cast<UnitCopy *>(opaque);
			OBSSource source = (*context.assign)(obs_sceneitem_get_source(original), context.canvas);
			OBSSceneItem item = source ? motionAddSource(context.scene, source) : nullptr;
			if (!item) { context.ok = false; return false; }
			context.engine->apply(item, PulseMotionEngine::capture(original), true);
			(*context.settings)(original, item);
			return true;
		}, &context);
		cloning.remove(unitKey);
		if (!context.ok) { cloneError = "Could not preserve a camera unit's layers."; return {}; }
		units.insert(unitKey, OBSSource(unit));
		return OBSSource(unit);
	};
	for (const ReferencePlan &plan : plans) {
		const QString portraitName = plan.name + " · Portrait";
		OBSSceneAutoRelease horizontal = obs_scene_create(plan.name.toUtf8().constData());
		if (!horizontal) return fail("Could not create “" + plan.name + "”.");
		created.emplace_back(obs_scene_get_source(horizontal));
		OBSSceneAutoRelease portrait = obs_canvas_scene_create(verticalCanvas, portraitName.toUtf8().constData());
		if (!portrait) return fail("Could not create “" + portraitName + "”.");
		created.emplace_back(obs_scene_get_source(portrait));
		OBSDataAutoRelease metadata = obs_source_get_private_settings(obs_scene_get_source(portrait));
		obs_data_set_string(metadata, "pulseweaver.horizontal_uuid", obs_source_get_uuid(obs_scene_get_source(horizontal)));
		obs_data_set_bool(metadata, "pulseweaver.follow_horizontal", false);
		obs_data_set_bool(metadata, "pulseweaver.native_vertical", true);
		struct CopiedItem { QString oldContainer; qint64 oldId; QString newContainer; OBSSceneItem item; Transform baseline; QString oldUuid; QString oldName; };
		std::vector<CopiedItem> copied;
		struct CopyContext { PulseMotionEngine *engine; obs_scene_t *destination; obs_canvas_t *canvas; QString oldContainer; QString newContainer;
			std::vector<CopiedItem> *items; std::function<OBSSource(obs_source_t *, obs_canvas_t *)> *assign;
			std::function<void(obs_sceneitem_t *, obs_sceneitem_t *)> *settings; bool ok = true; };
		auto copyCanvas = [&](obs_source_t *reference, obs_scene_t *destination, const QString &newContainer) {
			OBSCanvasAutoRelease canvas = obs_source_get_canvas(obs_scene_get_source(destination));
			if (!canvas) return false;
			CopyContext context{this, destination, canvas, QString::fromUtf8(obs_source_get_name(reference)), newContainer, &copied, &assignedSource, &copyItemSettings};
			obs_scene_enum_items(obs_scene_from_source(reference), [](obs_scene_t *, obs_sceneitem_t *original, void *opaque) {
				auto &context = *static_cast<CopyContext *>(opaque);
				obs_source_t *oldSource = obs_sceneitem_get_source(original);
				OBSSource source = (*context.assign)(oldSource, context.canvas);
				OBSSceneItem item = source ? motionAddSource(context.destination, source) : nullptr;
				if (!item) { context.ok = false; return false; }
				const Transform baseline = PulseMotionEngine::capture(original);
				context.engine->apply(item, baseline, true);
				(*context.settings)(original, item);
				context.items->push_back({context.oldContainer, obs_sceneitem_get_id(original), context.newContainer, item, baseline,
					QString::fromUtf8(obs_source_get_uuid(oldSource)), QString::fromUtf8(obs_source_get_name(oldSource))});
				return true;
			}, &context);
			return context.ok;
		};
		if (!copyCanvas(plan.horizontal, horizontal, plan.name) || !copyCanvas(plan.portrait, portrait, portraitName))
			return fail("Could not retain all layers from “" + plan.stage.value("name").toString() + "”.");
		QJsonArray initialTargets;
		for (const QJsonValue &value : plan.looks) {
			const QJsonObject original = value.toObject();
			QJsonArray targets;
			QSet<int> matched;
			for (int index = 0; index < int(copied.size()); ++index) {
				const CopiedItem &entry = copied[index];
				Transform target = entry.baseline;
				QJsonObject extra;
				const QJsonArray originals = original.value("items").toArray();
				for (int targetIndex = 0; targetIndex < originals.size(); ++targetIndex) {
					const QJsonObject candidate = originals.at(targetIndex).toObject();
					if (candidate.value("container").toString(original.value("container").toString()) != entry.oldContainer ||
						candidate.value("itemId").toVariant().toLongLong() != entry.oldId) continue;
					const QString uuid = candidate.value("sourceUuid").toString();
					if ((!uuid.isEmpty() && uuid != entry.oldUuid) ||
						(uuid.isEmpty() && !candidate.value("source").toString().isEmpty() &&
						candidate.value("source").toString() != entry.oldName))
						return fail("A layer in reference look “" + original.value("name").toString() + "” has changed identity. Save that reference look again.");
					target = deserialize(candidate.value("transform").toObject());
					extra = candidate;
					matched.insert(targetIndex);
				}
				obs_source_t *source = obs_sceneitem_get_source(entry.item);
				if (choices.value("disabledSources").toArray().contains(entry.oldUuid)) target.visible = false;
				extra.insert("container", entry.newContainer);
				extra.insert("itemId", QString::number(obs_sceneitem_get_id(entry.item)));
				extra.insert("source", QString::fromUtf8(obs_source_get_name(source)));
				extra.insert("sourceUuid", QString::fromUtf8(obs_source_get_uuid(source)));
				extra.insert("transform", serialize(target));
				targets.append(extra);
			}
			if (matched.size() != original.value("items").toArray().size())
				return fail("Reference look “" + original.value("name").toString() + "” contains a missing layer. Save it again before using it as a reference.");
			QJsonObject look = original;
			const QString referenceName = plan.stage.value("name").toString();
			QString label = original.value("name").toString();
			if (label.startsWith(referenceName + " · ")) label = label.mid(referenceName.size() + 3);
			const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
			if (firstId.isEmpty()) firstId = id;
			look.insert("version", 1); look.insert("id", id); look.insert("name", plan.name + " · " + label);
			look.insert("collection", collection); look.insert("container", plan.name); look.insert("stage", plan.name);
			look.insert("policy", "switch"); look.insert("activateScene", true); look.insert("restore", false);
			look.insert("draft", false); look.insert("items", targets);
			look.insert("summary", "Move " + plan.name + " to " + label + ".");
			if (setupWizard) look.insert("referenceLookId", original.value("id"));
			if (initialTargets.isEmpty()) initialTargets = targets;
			newActions.append(look);
		}
		for (int index = 0; index < int(copied.size()); ++index)
			apply(copied[index].item, deserialize(initialTargets.at(index).toObject().value("transform").toObject()), true);
		QJsonObject stage = plan.stage;
		stage.insert("name", plan.name); stage.insert("horizontal", plan.name); stage.insert("vertical", portraitName);
		stage.insert("referenceStage", plan.stage.value("name")); stage.insert("createdBy", "show-builder-reference");
		if (setupWizard) {
			stage.insert("createdBy", "setup-wizard-v1");
			stage.insert("sourceBindings", sourceBindings);
		}
		QJsonObject assignments = stage.value("assignments").toObject();
		for (auto it = assignments.begin(); it != assignments.end(); ++it) {
			QJsonObject assignment = it.value().toObject();
			assignment.insert("scene", assignment.value("canvas").toString() == "vertical" ? portraitName : plan.name);
			it.value() = assignment;
		}
		stage.insert("assignments", assignments);
		stages.append(stage);
	}
	for (const QJsonValue &look : newActions) actions.append(look);
	if (!save()) { actions = oldActions; return fail("Could not save the new looks."); }
	QSaveFile output(stagePath);
	const QByteArray bytes = QJsonDocument(stages).toJson(QJsonDocument::Indented);
	if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit()) {
		output.cancelWriting(); actions = oldActions; save();
		return fail("Could not save the new Stages. The reference show is intact.");
	}
	obs_frontend_save();
	editingId = firstId;
	refreshEditor();
	if (editor) loadActionIntoEditor(actionByIdentity(firstId));
	emitEvent("motion_catalogue_changed");
	const QString message = "Created " + prefix + " with " + QString::number(newActions.size()) +
		" editable looks. Landscape and portrait retain their reference framing. Save edits in Control, then run a saved look live when ready.";
	setStatus(message);
	return {{"ok", true}, {"message", message}, {"looks", newActions.size()}, {"stages", int(plans.size())}};
}

QJsonObject PulseMotionEngine::cloneReferenceStage(const QString &name, const QJsonObject &reference,
    const QJsonArray &wanted, const QJsonObject &choices, obs_scene_t *horizontal, obs_scene_t *portrait,
    std::vector<OBSSource> &created, QMap<QString, OBSSource> &units)
{
    auto fail = [](const QString &message) { return QJsonObject{{"ok", false}, {"message", message}}; };
    const QString prefix = name, portraitName = name + " · Portrait", collection = motionCollection();
    const bool setupWizard = true;
    const QJsonObject sourceBindings = choices.value("sourceBindings").toObject();
    const QJsonArray disabledSources = choices.value("disabledSources").toArray();
    const QString bindingKey = QString::fromUtf8(QJsonDocument(QJsonObject{{"bindings", sourceBindings}, {"disabled", disabledSources}}).toJson(QJsonDocument::Compact));
    for (auto it = sourceBindings.begin(); it != sourceBindings.end(); ++it) {
        OBSSourceAutoRelease from = obs_get_source_by_uuid(it.key().toUtf8().constData());
        OBSSourceAutoRelease to = obs_get_source_by_uuid(it.value().toString().toUtf8().constData());
        if (!from || !to || obs_scene_from_source(from) || obs_group_from_source(from) ||
            obs_scene_from_source(to) || obs_group_from_source(to) || !(obs_source_get_output_flags(to) & OBS_SOURCE_VIDEO) ||
            QString::fromUtf8(obs_source_get_unversioned_id(from)) != QString::fromUtf8(obs_source_get_unversioned_id(to)))
            return fail("A saved-layout source assignment is missing or incompatible.");
    }
    struct ReferencePlan { QString name; QJsonObject stage; OBSSource horizontal, portrait; QJsonArray looks; };
    OBSSourceAutoRelease fromH = motionSource(reference.value("horizontal").toString());
    OBSSourceAutoRelease fromV = motionSource(reference.value("vertical").toString());
    if (!fromH || !fromV || !obs_scene_from_source(fromH) || !obs_scene_from_source(fromV))
        return fail("A saved layout's landscape or portrait scene is missing.");
    ReferencePlan plan{name, reference, OBSSource(fromH), OBSSource(fromV), {}};
    QSet<QString> found;
    for (const auto &entry : actions) {
        const auto look = entry.toObject();
        if (look.value("kind").toString() == "layout" && !look.value("draft").toBool() &&
            look.value("container") == reference.value("horizontal") && wanted.contains(look.value("id")) &&
            (look.value("collection").toString().isEmpty() || look.value("collection").toString() == collection)) {
            plan.looks.append(look); found.insert(look.value("id").toString());
        }
    }
    if (wanted.isEmpty() || found.size() != wanted.size()) return fail("Choose valid saved Looks for this stage.");
    QString firstId;
    QJsonArray newActions;
	// Source units are isolated from the reference; raw captures and business widgets
	// are reused. Selected Looks share one cloned unit per destination canvas.
	QString cloneError;
	std::function<void(obs_sceneitem_t *, obs_sceneitem_t *)> copyItemSettings = [](obs_sceneitem_t *original, obs_sceneitem_t *copy) {
		obs_sceneitem_set_scale_filter(copy, obs_sceneitem_get_scale_filter(original));
		obs_sceneitem_set_blending_method(copy, obs_sceneitem_get_blending_method(original));
		obs_sceneitem_set_blending_mode(copy, obs_sceneitem_get_blending_mode(original));
		OBSDataAutoRelease from = obs_sceneitem_get_private_settings(original);
		OBSDataAutoRelease to = obs_sceneitem_get_private_settings(copy);
		obs_data_apply(to, from);
		for (bool show : {false, true}) {
			OBSSource transition = obs_sceneitem_get_transition(original, show);
			obs_sceneitem_set_transition(copy, show, transition);
			obs_sceneitem_set_transition_duration(copy, show, obs_sceneitem_get_transition_duration(original, show));
		}
	};
	QSet<QString> cloning;
	std::function<OBSSource(obs_source_t *, obs_canvas_t *)> assignedSource;
	assignedSource = [&](obs_source_t *source, obs_canvas_t *canvas) -> OBSSource {
		const QString uuid = QString::fromUtf8(obs_source_get_uuid(source));
		if (sourceBindings.contains(uuid)) {
			OBSSourceAutoRelease replacement = obs_get_source_by_uuid(sourceBindings.value(uuid).toString().toUtf8().constData());
			return OBSSource(replacement);
		}
		obs_scene_t *scene = obs_group_from_source(source);
		if (!scene) scene = obs_scene_from_source(source);
		if (!setupWizard || !scene) return OBSSource(source);
		const QString unitKey = uuid + "/" + QString::fromUtf8(obs_canvas_get_uuid(canvas)) + "/" + bindingKey;
		if (units.contains(unitKey)) return units.value(unitKey);
		if (cloning.contains(unitKey)) { cloneError = "A camera unit contains a circular scene reference."; return {}; }
		cloning.insert(unitKey);
		const QString unitName = prefix + " · Unit · " + QUuid::createUuid().toString(QUuid::WithoutBraces);
		OBSSceneAutoRelease copy = obs_canvas_scene_create(canvas, unitName.toUtf8().constData());
		if (!copy) { cloneError = "Could not create a camera unit."; return {}; }
		obs_source_t *unit = obs_scene_get_source(copy);
		created.emplace_back(unit);
		OBSDataAutoRelease settings = obs_data_create();
		obs_data_set_bool(settings, "custom_size", true);
		obs_data_set_int(settings, "cx", obs_source_get_width(source));
		obs_data_set_int(settings, "cy", obs_source_get_height(source));
		obs_source_update(unit, settings);
		obs_source_load(unit);
		obs_source_copy_filters(unit, source);
		OBSDataAutoRelease originalMeta = obs_source_get_private_settings(source);
		OBSDataAutoRelease metadata = obs_source_get_private_settings(unit);
		obs_data_apply(metadata, originalMeta);
		obs_data_set_bool(metadata, "pulseweaver.motion_graphic", motionGraphicSwitch(obs_source_get_name(source), source));
		struct UnitCopy { PulseMotionEngine *engine; obs_scene_t *scene; obs_canvas_t *canvas;
			std::function<OBSSource(obs_source_t *, obs_canvas_t *)> *assign; std::function<void(obs_sceneitem_t *, obs_sceneitem_t *)> *settings; const QJsonArray *disabled; bool ok = true; } context{this, copy, canvas, &assignedSource, &copyItemSettings, &disabledSources};
		obs_scene_enum_items(scene, [](obs_scene_t *, obs_sceneitem_t *original, void *opaque) {
			auto &context = *static_cast<UnitCopy *>(opaque);
			OBSSource source = (*context.assign)(obs_sceneitem_get_source(original), context.canvas);
			OBSSceneItem item = source ? motionAddSource(context.scene, source) : nullptr;
			if (!item) { context.ok = false; return false; }
			context.engine->apply(item, PulseMotionEngine::capture(original), true);
            if (context.disabled->contains(QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(original))))) obs_sceneitem_set_visible(item, false);
			(*context.settings)(original, item);
			return true;
		}, &context);
		cloning.remove(unitKey);
		if (!context.ok) { cloneError = "Could not preserve a camera unit's layers."; return {}; }
		units.insert(unitKey, OBSSource(unit));
		return OBSSource(unit);
	};
	struct CopiedItem { QString oldContainer; qint64 oldId; QString newContainer; OBSSceneItem item; Transform baseline; QString oldUuid; QString oldName; };
	std::vector<CopiedItem> copied;
	struct CopyContext { PulseMotionEngine *engine; obs_scene_t *destination; obs_canvas_t *canvas; QString oldContainer; QString newContainer;
		std::vector<CopiedItem> *items; std::function<OBSSource(obs_source_t *, obs_canvas_t *)> *assign;
		std::function<void(obs_sceneitem_t *, obs_sceneitem_t *)> *settings; bool ok = true; };
	auto copyCanvas = [&](obs_source_t *reference, obs_scene_t *destination, const QString &newContainer) {
		OBSCanvasAutoRelease canvas = obs_source_get_canvas(obs_scene_get_source(destination));
		if (!canvas) return false;
		CopyContext context{this, destination, canvas, QString::fromUtf8(obs_source_get_name(reference)), newContainer, &copied, &assignedSource, &copyItemSettings};
		obs_scene_enum_items(obs_scene_from_source(reference), [](obs_scene_t *, obs_sceneitem_t *original, void *opaque) {
			auto &context = *static_cast<CopyContext *>(opaque);
			obs_source_t *oldSource = obs_sceneitem_get_source(original);
			OBSSource source = (*context.assign)(oldSource, context.canvas);
			OBSSceneItem item = source ? motionAddSource(context.destination, source) : nullptr;
			if (!item) { context.ok = false; return false; }
			const Transform baseline = PulseMotionEngine::capture(original);
			context.engine->apply(item, baseline, true);
			(*context.settings)(original, item);
			context.items->push_back({context.oldContainer, obs_sceneitem_get_id(original), context.newContainer, item, baseline,
				QString::fromUtf8(obs_source_get_uuid(oldSource)), QString::fromUtf8(obs_source_get_name(oldSource))});
			return true;
		}, &context);
		return context.ok;
	};
	if (!copyCanvas(plan.horizontal, horizontal, plan.name) || !copyCanvas(plan.portrait, portrait, portraitName))
		return fail("Could not retain all layers from “" + plan.stage.value("name").toString() + "”.");
	QJsonArray initialTargets;
	for (const QJsonValue &value : plan.looks) {
		const QJsonObject original = value.toObject();
		QJsonArray targets;
		QSet<int> matched;
		for (int index = 0; index < int(copied.size()); ++index) {
			const CopiedItem &entry = copied[index];
			Transform target = entry.baseline;
			QJsonObject extra;
			const QJsonArray originals = original.value("items").toArray();
			for (int targetIndex = 0; targetIndex < originals.size(); ++targetIndex) {
				const QJsonObject candidate = originals.at(targetIndex).toObject();
				if (candidate.value("container").toString(original.value("container").toString()) != entry.oldContainer ||
					candidate.value("itemId").toVariant().toLongLong() != entry.oldId) continue;
				const QString uuid = candidate.value("sourceUuid").toString();
				if ((!uuid.isEmpty() && uuid != entry.oldUuid) ||
					(uuid.isEmpty() && !candidate.value("source").toString().isEmpty() &&
					candidate.value("source").toString() != entry.oldName))
					return fail("A layer in reference look “" + original.value("name").toString() + "” has changed identity. Save that reference look again.");
				target = deserialize(candidate.value("transform").toObject());
				extra = candidate;
				matched.insert(targetIndex);
			}
			obs_source_t *source = obs_sceneitem_get_source(entry.item);
			if (choices.value("disabledSources").toArray().contains(entry.oldUuid)) target.visible = false;
			extra.insert("container", entry.newContainer);
			extra.insert("itemId", QString::number(obs_sceneitem_get_id(entry.item)));
			extra.insert("source", QString::fromUtf8(obs_source_get_name(source)));
			extra.insert("sourceUuid", QString::fromUtf8(obs_source_get_uuid(source)));
			extra.insert("transform", serialize(target));
			targets.append(extra);
		}
		if (matched.size() != original.value("items").toArray().size())
			return fail("Reference look “" + original.value("name").toString() + "” contains a missing layer. Save it again before using it as a reference.");
		QJsonObject look = original;
		const QString referenceName = plan.stage.value("name").toString();
		QString label = original.value("name").toString();
		if (label.startsWith(referenceName + " · ")) label = label.mid(referenceName.size() + 3);
		const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
		if (firstId.isEmpty()) firstId = id;
		look.insert("version", 1); look.insert("id", id); look.insert("name", plan.name + " · " + label);
		look.insert("collection", collection); look.insert("container", plan.name); look.insert("stage", plan.name);
		look.insert("policy", "switch"); look.insert("activateScene", true); look.insert("restore", false);
		look.insert("draft", false); look.insert("items", targets);
		look.insert("summary", "Move " + plan.name + " to " + label + ".");
		if (setupWizard) look.insert("referenceLookId", original.value("id"));
		if (initialTargets.isEmpty()) initialTargets = targets;
		newActions.append(look);
	}
	for (int index = 0; index < int(copied.size()); ++index)
		apply(copied[index].item, deserialize(initialTargets.at(index).toObject().value("transform").toObject()), true);
	QJsonObject stage = plan.stage;
	stage.insert("name", plan.name); stage.insert("horizontal", plan.name); stage.insert("vertical", portraitName);
	stage.insert("referenceStage", plan.stage.value("name")); stage.insert("createdBy", "show-builder-reference");
	if (setupWizard) {
		stage.insert("createdBy", "setup-wizard-v1");
		stage.insert("sourceBindings", sourceBindings);
	}
	QJsonObject assignments = stage.value("assignments").toObject();
	for (auto it = assignments.begin(); it != assignments.end(); ++it) {
		QJsonObject assignment = it.value().toObject();
		assignment.insert("scene", assignment.value("canvas").toString() == "vertical" ? portraitName : plan.name);
		it.value() = assignment;
	}
	stage.insert("assignments", assignments);
    stage.insert("createdBy", "show-builder-v2");
    return {{"ok", true}, {"stage", stage}, {"actions", newActions}};
}

QJsonObject PulseMotionEngine::createGuidedShow(const QJsonObject &choices)
{
	if (!originalStoreValid) return {{"ok", false}, {"message", "The protected motion store is unreadable."}};
	if (choices.value("schema").toInt() == 2) return createThemedShow(choices);
	if (choices.contains("references")) return createReferencedShow(choices);
	const QString prefix = cleanName(choices.value("name").toString(), "My Show");
	QJsonObject selected = choices.value("roles").toObject();
	const QJsonObject newSourceSpecs = choices.value("newSources").toObject();
	QMap<QString, QString> portraitSourceIds;
	QMap<QString, QString> sourceNames;
	for (auto it = selected.begin(); it != selected.end(); ++it) {
		const QString uuid = it.value().toString();
		if (uuid.isEmpty()) continue;
		if (uuid.startsWith("new:")) {
			const QString sourceRole = uuid.mid(4);
			const QJsonObject spec = newSourceSpecs.value(sourceRole).toObject();
			const QString sourceName = spec.value("name").toString().trimmed();
			if (sourceName.isEmpty() || spec.value("role").toString() != sourceRole)
				return {{"ok", false}, {"message", "Finish setting up the new source for " + it.key() + "."}};
			OBSSourceAutoRelease existing = obs_get_source_by_name(sourceName.toUtf8().constData());
			bool duplicate = false;
			for (auto previous = sourceNames.cbegin(); previous != sourceNames.cend(); ++previous)
				if (previous.value() == sourceName && selected.value(previous.key()).toString() != uuid) duplicate = true;
			if (existing || duplicate)
				return {{"ok", false}, {"message", "The source name “" + sourceName + "” is already in use."}};
			sourceNames.insert(it.key(), sourceName);
			continue;
		}
		OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.toUtf8().constData());
		if (!source || !(obs_source_get_output_flags(source) & OBS_SOURCE_VIDEO) ||
			obs_scene_from_source(source) || obs_group_from_source(source))
			return {{"ok", false}, {"message", "A selected source is missing: " + it.key() + ". Choose it again."}};
		sourceNames.insert(it.key(), QString::fromUtf8(obs_source_get_name(source)));
	}
	const QJsonArray requested = choices.value("stages").toArray();
	if (requested.isEmpty()) return {{"ok", false}, {"message", "Choose at least one stage."}};
	const QJsonObject roleFraming = choices.value("framing").toObject();
	QMap<int, QString> selectedAudio;
	const QJsonObject audioChoices = choices.value("audioDevices").toObject();
	for (const int channel : {1, 3}) {
		const QString device = audioChoices.value(QString::number(channel)).toString();
		if (device.isEmpty() || device == "disabled") { selectedAudio.insert(channel, device); continue; }
		const char *sourceId = channel == 1 ? "wasapi_output_capture" : "wasapi_input_capture";
		obs_properties_t *properties = obs_get_source_properties(sourceId);
		obs_property_t *list = properties ? obs_properties_get(properties, "device_id") : nullptr;
		bool found = false;
		if (list) for (size_t i = 0; i < obs_property_list_item_count(list); ++i)
			if (device == QString::fromUtf8(obs_property_list_item_string(list, i))) { found = true; break; }
		if (properties) obs_properties_destroy(properties);
		if (!found)
			return {{"ok", false}, {"message", "The selected audio device is unavailable. Reopen the sound step and choose another device."}};
		selectedAudio.insert(channel, device);
	}
	QString musicName;
	const QString musicUuid = choices.value("musicSource").toString();
	if (!musicUuid.isEmpty()) {
		OBSSourceAutoRelease music = obs_get_source_by_uuid(musicUuid.toUtf8().constData());
		if (!music || !(obs_source_get_output_flags(music) & OBS_SOURCE_AUDIO))
			return {{"ok", false}, {"message", "The selected music source is no longer available. Choose it again."}};
		if (selected.value("game").toString() == musicUuid)
			return {{"ok", false}, {"message", "Use a dedicated music source. Excluding the Gameplay source would remove its picture from YouTube and Kick too."}};
		musicName = QString::fromUtf8(obs_source_get_name(music));
	}
	const QString style = choices.value("style").toString("corner");
	if (style != "corner" && style != "split" && style != "full")
		return {{"ok", false}, {"message", "Choose one of the shown layouts."}};
	const QString transition = choices.value("transition").toString("fade");
	OBSCanvasAutoRelease verticalCanvas = obs_get_canvas_by_name("Pulse Weaver Vertical");
	if (!verticalCanvas)
		return {{"ok", false}, {"message", "The portrait canvas is still starting. Open Show, wait for its portrait preview, then try again."}};
	obs_video_info horizontalInfo{}, verticalInfo{};
	if (!obs_get_video_info(&horizontalInfo) || !obs_canvas_get_video_info(verticalCanvas, &verticalInfo) ||
		!horizontalInfo.base_width || !horizontalInfo.base_height || !verticalInfo.base_width || !verticalInfo.base_height)
		return {{"ok", false}, {"message", "Both video canvases must be ready before creating a show."}};

	struct LookPlan { QString name; QString main; QString supporting; QString graphic; };
	struct StagePlan { QString suffix; std::vector<LookPlan> looks; };
	std::vector<StagePlan> plans;
	auto choose = [&sourceNames](const QStringList &roles) {
		for (const QString &role : roles) if (sourceNames.contains(role)) return role;
		return QString();
	};
	auto distinct = [&selected](const QString &first, const QString &second) {
		return first.isEmpty() || second.isEmpty() || selected.value(first) != selected.value(second);
	};
	for (const QJsonValue &value : requested) {
		const QString stage = value.toString();
		StagePlan plan{stage, {}};
		if (stage == "Starting") {
			const QString background = choose({"secondary", "desktop", "game"});
			const QString graphic = choose({"starting"});
			const QString main = background.isEmpty() ? graphic : background;
			if (!main.isEmpty()) plan.looks.push_back({"Starting", main, choose({"alertCamera"}), main == graphic ? QString() : graphic});
		} else if (stage == "Hangout") {
			const QString main = choose({"camera", "secondary", "desktop"});
			QString other = main == "camera" ? choose({"secondary", "desktop"}) :
				main == "secondary" ? choose({"camera", "desktop"}) : choose({"camera", "secondary"});
			if (!distinct(main, other)) other.clear();
			if (!main.isEmpty()) plan.looks.push_back({"Main focus", main, other});
			if (!other.isEmpty() && other != main) plan.looks.push_back({"Swap focus", other, main});
			if (sourceNames.contains("desktop") && main != "desktop" && other != "desktop")
				plan.looks.push_back({"Screen focus", "desktop", main});
		} else if (stage == "Gameplay") {
			const QString main = choose({"game", "desktop"});
			QString other = choose({"camera", "secondary"});
			if (!distinct(main, other)) other.clear();
			if (!main.isEmpty()) {
				plan.looks.push_back({"Gameplay", main, other});
				if (!other.isEmpty() && style != "full") plan.looks.push_back({"Content focus", main, {}});
				if (!other.isEmpty()) plan.looks.push_back({"Swap focus", other, main});
			}
		} else if (stage == "Intermission") {
			const QString background = choose({"secondary", "desktop", "game"});
			const QString brb = choose({"brb"});
			const QString brbMain = background.isEmpty() ? brb : background;
			if (!brbMain.isEmpty()) plan.looks.push_back({"BRB", brbMain, {}, brbMain == brb ? QString() : brb});
			if (sourceNames.contains("ending")) {
				const QString endingMain = background.isEmpty() ? QString("ending") : background;
				plan.looks.push_back({"Ending", endingMain, {}, endingMain == "ending" ? QString() : QString("ending")});
			}
		} else if (stage == "Celebration") {
			const QString background = choose({"camera", "secondary", "game", "desktop"});
			const QString graphic = choose({"celebration"});
			const QString main = background.isEmpty() ? graphic : background;
			if (!main.isEmpty()) plan.looks.push_back({"Raid welcome", main,
				main == "camera" ? QString() : choose({"camera"}), main == graphic ? QString() : graphic});
		} else return {{"ok", false}, {"message", "Unknown stage choice: " + stage}};
		if (plan.looks.empty())
			return {{"ok", false}, {"message", "Assign a source for " + stage + " or uncheck that stage."}};
		plans.push_back(std::move(plan));
	}

	const QString stagePath = QDir::cleanPath(QDir(QFileInfo(storagePath).absolutePath()).absoluteFilePath("../../pulseweaver-stages.json"));
	QFile stagesFile(stagePath);
	QJsonArray stages;
	if (stagesFile.exists()) {
		if (!stagesFile.open(QIODevice::ReadOnly)) return {{"ok", false}, {"message", "Could not read the Stage catalogue."}};
		const QJsonDocument document = QJsonDocument::fromJson(stagesFile.readAll());
		stagesFile.close();
		if (!document.isArray()) return {{"ok", false}, {"message", "The Stage catalogue is invalid. Repair it before building a show."}};
		stages = document.array();
	}
	for (const StagePlan &plan : plans) {
		const QString name = prefix + " · " + plan.suffix;
		for (auto it = sourceNames.cbegin(); it != sourceNames.cend(); ++it)
			if (it.value() == name || it.value() == name + " · Portrait")
				return {{"ok", false}, {"message", "The source name “" + it.value() + "” conflicts with a new Stage. Rename that source before creating the show."}};
		for (const QJsonValue &value : stages)
			if (value.toObject().value("name").toString() == name)
				return {{"ok", false}, {"message", "A Stage named “" + name + "” exists. Choose another show name."}};
		OBSSourceAutoRelease horizontal = obs_get_source_by_name(name.toUtf8().constData());
		OBSSceneAutoRelease portrait = obs_canvas_get_scene_by_name(verticalCanvas, (name + " · Portrait").toUtf8().constData());
		if (horizontal || portrait)
			return {{"ok", false}, {"message", "A scene named “" + name + "” exists. Choose another show name."}};
	}

	const QJsonArray oldActions = actions;
	std::vector<obs_source_t *> created;
	std::vector<obs_source_t *> createdSources;
	QStringList createdFiles;
	QJsonArray newActions;
	auto rollbackScenes = [&created, &createdSources, &createdFiles] {
		for (auto it = created.rbegin(); it != created.rend(); ++it)
			if (*it) obs_source_remove(*it);
		for (auto it = createdSources.rbegin(); it != createdSources.rend(); ++it) {
			obs_source_remove(*it);
			obs_source_release(*it);
		}
		for (const QString &path : createdFiles) QFile::remove(path);
	};
	auto fail = [&rollbackScenes](const QString &message) -> QJsonObject {
		rollbackScenes();
		return {{"ok", false}, {"message", message}};
	};
	const QString collection = motionCollection();
	QMap<QString, QString> createdRoleIds;
	QMap<int, obs_source_t *> newAudioSources;
	for (auto it = selectedAudio.cbegin(); it != selectedAudio.cend(); ++it) {
		if (it.value().isEmpty() || it.value() == "disabled") continue;
		OBSSourceAutoRelease current = obs_get_output_source(it.key());
		if (current) continue;
		const QString label = it.key() == 1 ? "Desktop audio" : "Microphone";
		const QString name = prefix + " · " + label;
		OBSSourceAutoRelease nameInUse = obs_get_source_by_name(name.toUtf8().constData());
		if (nameInUse) return fail("An audio source named “" + name + "” already exists. Choose another show name.");
		OBSDataAutoRelease audioSettings = obs_data_create();
		obs_data_set_string(audioSettings, "device_id", it.value().toUtf8().constData());
		obs_source_t *source = obs_source_create(it.key() == 1 ? "wasapi_output_capture" : "wasapi_input_capture",
			name.toUtf8().constData(), audioSettings, nullptr);
		if (!source) return fail("Could not create the selected " + label + " device.");
		createdSources.push_back(source);
		newAudioSources.insert(it.key(), source);
	}
	for (auto it = newSourceSpecs.begin(); it != newSourceSpecs.end(); ++it) {
		if (!std::any_of(selected.begin(), selected.end(), [&](const QJsonValue &value) { return value.toString() == "new:" + it.key(); })) continue;
		const QJsonObject spec = it.value().toObject();
		const QString name = spec.value("name").toString();
		const QString kind = spec.value("kind").toString();
		const QString target = spec.value("target").toString();
		const QString url = spec.value("url").toString();
		if (kind != "dshow_input" && kind != "monitor_capture" && kind != "window_capture" &&
			kind != "game_capture" && kind != "browser_source" && kind != "builtin_graphic")
			return fail("Unsupported source type for “" + name + "”.");
		OBSDataAutoRelease settings = obs_data_create();
		QString actualKind = kind;
		if (kind == "dshow_input") obs_data_set_string(settings, "video_device_id", target.toUtf8().constData());
		else if (kind == "monitor_capture") {
			obs_properties_t *properties = obs_get_source_properties("monitor_capture");
			const bool modern = properties && obs_properties_get(properties, "monitor_id");
			if (properties) obs_properties_destroy(properties);
			if (modern) obs_data_set_string(settings, "monitor_id", target.toUtf8().constData());
			else obs_data_set_int(settings, "monitor", target.toInt());
		}
		else if (kind == "window_capture") obs_data_set_string(settings, "window", target.toUtf8().constData());
		else if (kind == "game_capture") {
			obs_data_set_string(settings, "capture_mode", target.isEmpty() ? "any_fullscreen" : "window");
			if (!target.isEmpty()) obs_data_set_string(settings, "window", target.toUtf8().constData());
		} else if (kind == "browser_source") {
			if (QUrl(url).scheme() != "https" && QUrl(url).scheme() != "http")
				return fail("Use a complete https:// or http:// URL for “" + name + "”.");
			obs_data_set_string(settings, "url", url.toUtf8().constData());
			obs_data_set_int(settings, "width", it.key() == "portraitChat" ? verticalInfo.base_width : horizontalInfo.base_width);
			obs_data_set_int(settings, "height", it.key() == "portraitChat" ? verticalInfo.base_height : horizontalInfo.base_height);
		} else {
			actualKind = "browser_source";
			const QString title = it.key() == "starting" ? "STARTING" : it.key() == "brb" ? "BE RIGHT BACK" :
				it.key() == "ending" ? "STREAM ENDED" : "WELCOME";
			const QString filePath = QDir(QFileInfo(storagePath).absolutePath()).absoluteFilePath(
				"show-graphics/" + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".html");
			if (!QDir().mkpath(QFileInfo(filePath).absolutePath())) return fail("Could not create the show graphics folder.");
			const QByteArray html = QString("<!doctype html><html><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
				"<style>html,body{margin:0;width:100%;height:100%;background:transparent;overflow:hidden}body{display:grid;place-items:center;font-family:Arial,sans-serif}"
				".title{padding:.12em .42em;border-radius:.24em;color:white;text-align:center;font-size:clamp(48px,7vw,140px);font-weight:900;letter-spacing:.035em;"
				"text-shadow:0 3px 18px #160525,0 0 38px #922cea;background:linear-gradient(100deg,#150e2cba,#190b33a0);box-shadow:0 0 48px #7e24dc66}"
				"@media(max-aspect-ratio:1/1){.title{box-sizing:border-box;max-width:88vw;font-size:clamp(84px,14vw,170px);line-height:1.05}"
				"body.ending{align-items:start;padding-top:10vh;box-sizing:border-box}}</style>"
				"<body class='%2'><div class='title'>%1</div></body></html>").arg(title, it.key()).toUtf8();
			QSaveFile graphic(filePath);
			if (!graphic.open(QIODevice::WriteOnly) || graphic.write(html) != html.size() || !graphic.commit()) {
				graphic.cancelWriting(); return fail("Could not save the graphic for “" + name + "”.");
			}
			createdFiles.append(filePath);
			obs_data_set_bool(settings, "is_local_file", true);
			obs_data_set_string(settings, "local_file", QDir::toNativeSeparators(filePath).toUtf8().constData());
			obs_data_set_int(settings, "width", horizontalInfo.base_width);
			obs_data_set_int(settings, "height", horizontalInfo.base_height);
		}
		obs_source_t *source = obs_source_create(actualKind.toUtf8().constData(), name.toUtf8().constData(), settings, nullptr);
		if (!source) return fail("Could not create “" + name + "”. Check that its source type is installed.");
		createdSources.push_back(source);
		createdRoleIds.insert(it.key(), QString::fromUtf8(obs_source_get_uuid(source)));
		if (kind == "builtin_graphic") {
			const QString portraitName = name + " · Portrait";
			OBSSourceAutoRelease existing = obs_get_source_by_name(portraitName.toUtf8().constData());
			if (existing) return fail("The portrait graphic name “" + portraitName + "” is already in use.");
			OBSDataAutoRelease portraitSettings = obs_data_create();
			obs_data_set_bool(portraitSettings, "is_local_file", true);
			obs_data_set_string(portraitSettings, "local_file", obs_data_get_string(settings, "local_file"));
			obs_data_set_int(portraitSettings, "width", verticalInfo.base_width);
			obs_data_set_int(portraitSettings, "height", verticalInfo.base_height);
			obs_source_t *portraitSource = obs_source_create("browser_source", portraitName.toUtf8().constData(), portraitSettings, nullptr);
			if (!portraitSource) return fail("Could not create the portrait graphic for “" + name + "”.");
			createdSources.push_back(portraitSource);
			portraitSourceIds.insert(it.key(), QString::fromUtf8(obs_source_get_uuid(portraitSource)));
		}
	}
	for (const QString &role : selected.keys()) {
		const QString id = selected.value(role).toString();
		if (id.startsWith("new:")) selected.insert(role, createdRoleIds.value(id.mid(4)));
	}
	const QJsonObject previousAssignments = stages.isEmpty() ? QJsonObject{} : stages.first().toObject().value("assignments").toObject();
	for (const StagePlan &plan : plans) {
		const QString name = prefix + " · " + plan.suffix;
		const QString portraitName = name + " · Portrait";
		OBSSceneAutoRelease horizontal = obs_scene_create(name.toUtf8().constData());
		if (!horizontal) return fail("Could not create the landscape scene for “" + name + "”.");
		created.push_back(obs_scene_get_source(horizontal));
		OBSSceneAutoRelease portrait = obs_canvas_scene_create(verticalCanvas, portraitName.toUtf8().constData());
		if (!portrait) return fail("Could not create the portrait scene for “" + name + "”.");
		created.push_back(obs_scene_get_source(portrait));
		OBSDataAutoRelease portraitSettings = obs_source_get_private_settings(obs_scene_get_source(portrait));
		obs_data_set_string(portraitSettings, "pulseweaver.horizontal_uuid", obs_source_get_uuid(obs_scene_get_source(horizontal)));
		obs_data_set_bool(portraitSettings, "pulseweaver.follow_horizontal", false);
		obs_data_set_bool(portraitSettings, "pulseweaver.native_vertical", true);
		QStringList itemRoles;
		for (const LookPlan &look : plan.looks)
			for (const QString &role : {look.main, look.supporting, look.graphic})
				if (!role.isEmpty() && !itemRoles.contains(role)) itemRoles.append(role);
		for (const QString &role : {QString("landscapeChat"), QString("portraitChat"), QString("alerts"), QString("captions")})
			if (sourceNames.contains(role) && !itemRoles.contains(role)) itemRoles.append(role);
		struct RoleItems { QString role; OBSSceneItem horizontal; OBSSceneItem portrait; };
		std::vector<RoleItems> items;
		for (const QString &role : itemRoles) {
			const QString uuid = selected.value(role).toString();
			OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.toUtf8().constData());
			if (!source) return fail("Source “" + role + "” disappeared while creating the show.");
			if (role == "starting" || role == "brb" || role == "ending" || role == "celebration" ||
				role == "landscapeChat" || role == "portraitChat" || role == "alerts" || role == "captions") {
				OBSDataAutoRelease metadata = obs_source_get_private_settings(source);
				obs_data_set_bool(metadata, "pulseweaver.motion_graphic", true);
			}
			OBSSourceAutoRelease portraitSource = portraitSourceIds.contains(role) ?
				obs_get_source_by_uuid(portraitSourceIds.value(role).toUtf8().constData()) : obs_get_source_by_uuid(uuid.toUtf8().constData());
			if (!portraitSource) return fail("Portrait source “" + role + "” disappeared while creating the show.");
			RoleItems pair{role, {}, {}};
			if (role != "portraitChat") pair.horizontal = OBSSceneItem(motionAddSource(horizontal, source));
			if (role != "landscapeChat") pair.portrait = OBSSceneItem(motionAddSource(portrait, portraitSource));
			if ((role != "portraitChat" && !pair.horizontal) || (role != "landscapeChat" && !pair.portrait))
				return fail("Could not add “" + sourceNames.value(role) + "” to the new scenes.");
			items.push_back(std::move(pair));
		}
		auto appendCanvasTargets = [this, &items, &sourceNames, &roleFraming, style](QJsonArray &targets,
			const LookPlan &look, const QString &container, bool portraitCanvas, float width, float height) {
			auto isOverlay = [portraitCanvas, &look](const QString &role) {
				return (!look.graphic.isEmpty() && role == look.graphic) || role == "alerts" || role == "captions" ||
					role == (portraitCanvas ? "portraitChat" : "landscapeChat");
			};
			const bool showSupporting = !look.supporting.isEmpty() && style != "full";
			int overlayOrder = int(items.size());
			int hiddenOrder = 2;
			for (const RoleItems &entry : items) {
				OBSSceneItem item = portraitCanvas ? entry.portrait : entry.horizontal;
				if (!item) continue;
				Transform transform = capture(item);
				const bool overlay = isOverlay(entry.role);
				transform.order = overlay ? overlayOrder++ :
					showSupporting && entry.role == look.supporting ? 1 :
					entry.role == look.main ? 0 : hiddenOrder++;
				transform.rotation = 0;
				transform.crop = {};
				if (roleFraming.contains(entry.role)) {
					const Transform framed = deserialize(roleFraming.value(entry.role).toObject());
					transform.crop = framed.crop;
					transform.rotation = framed.rotation;
					transform.scale = {framed.scale.x < 0 ? -1.0f : 1.0f,
						framed.scale.y < 0 ? -1.0f : 1.0f};
				}
				transform.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
				transform.pos = {0, 0};
				transform.bounds = {width, height};
				transform.boundsAlignment = OBS_ALIGN_CENTER;
				transform.boundsCrop = true;
				transform.boundsType = OBS_BOUNDS_SCALE_OUTER;
				transform.visible = entry.role == look.main || (entry.role == look.supporting && showSupporting) || overlay;
				if (overlay && entry.role != look.graphic) {
					transform.scale = {1, 1};
					transform.bounds = {width, height};
					transform.boundsType = OBS_BOUNDS_SCALE_INNER;
					transform.boundsCrop = false;
					transform.locked = true;
				} else if (entry.role == look.supporting && style != "full") {
					if (portraitCanvas) {
						transform.pos = {0, 0}; transform.bounds = {width, height / 3};
					} else if (style == "split") {
						transform.pos = {width * .5f, 0}; transform.bounds = {width * .5f, height};
					} else {
						transform.pos = {width * .72f, height * .04f};
						transform.bounds = {width * .25f, height * .28f};
					}
				} else if (entry.role == look.main && !look.supporting.isEmpty() && style != "full") {
					if (portraitCanvas) {
						transform.pos = {0, height / 3}; transform.bounds = {width, height * 2 / 3};
					} else if (style == "split") {
						transform.bounds = {width * .5f, height};
					}
				}
				obs_source_t *itemSource = obs_sceneitem_get_source(item);
				targets.append(QJsonObject{{"container", container}, {"itemId", QString::number(obs_sceneitem_get_id(item))},
					{"source", QString::fromUtf8(obs_source_get_name(itemSource))},
					{"sourceUuid", QString::fromUtf8(obs_source_get_uuid(itemSource))}, {"graphic", overlay},
					{"sourceWidth", int(obs_source_get_width(itemSource))}, {"sourceHeight", int(obs_source_get_height(itemSource))},
					{"transform", serialize(transform)}});
			}
		};
		const int firstLook = newActions.size();
		for (const LookPlan &look : plan.looks) {
			QJsonArray targets;
			appendCanvasTargets(targets, look, name, false, float(horizontalInfo.base_width), float(horizontalInfo.base_height));
			appendCanvasTargets(targets, look, portraitName, true, float(verticalInfo.base_width), float(verticalInfo.base_height));
			newActions.append(QJsonObject{{"version", 1}, {"id", QUuid::createUuid().toString(QUuid::WithoutBraces)},
				{"name", name + " · " + look.name}, {"kind", "layout"}, {"collection", collection},
				{"container", name}, {"policy", "switch"}, {"stage", name}, {"activateScene", true},
				{"durationMs", PulseShow::DefaultMovementDurationMs}, {"restore", false}, {"items", targets},
				{"summary", "Move " + name + " to " + look.name + "."}});
		}
		const QJsonArray initial = newActions.at(firstLook).toObject().value("items").toArray();
		for (const QJsonValue &value : initial) {
			const QJsonObject target = value.toObject();
			obs_scene_t *scene = target.value("container").toString() == name ? horizontal.Get() : portrait.Get();
			if (OBSSceneItem item = obs_scene_find_sceneitem_by_id(scene, target.value("itemId").toString().toLongLong()))
				apply(item, deserialize(target.value("transform").toObject()), true);
		}
		QJsonObject assignments;
		for (const QString &provider : {QString("twitch"), QString("youtube"), QString("kick"), QString("recording")}) {
			for (const QString &route : {QString("horizontal"), QString("vertical")}) {
				const QString key = provider + "_" + route;
				QJsonArray excluded = previousAssignments.value(key).toObject().value("excluded").toArray();
				if (!musicName.isEmpty() && (provider == "youtube" || provider == "kick") && !excluded.contains(musicName))
					excluded.append(musicName);
				assignments.insert(key, QJsonObject{{"canvas", route}, {"scene", route == "horizontal" ? name : portraitName},
					{"excluded", excluded}});
			}
		}
		stages.append(QJsonObject{{"name", name}, {"horizontal", name}, {"vertical", portraitName},
			{"horizontalTransition", transition}, {"horizontalDurationMs", 500},
			{"verticalTransition", transition}, {"verticalDurationMs", 500}, {"assignments", assignments},
			{"sourceRoles", selected}, {"layoutStyle", style}, {"createdBy", "show-builder"}});
	}

	for (const QJsonValue &value : newActions) actions.append(value);
	if (!save()) { actions = oldActions; return fail("Could not save the new looks. No stages were added."); }
	QDir().mkpath(QFileInfo(stagePath).absolutePath());
	QSaveFile out(stagePath);
	const QByteArray data = QJsonDocument(stages).toJson(QJsonDocument::Indented);
	if (!out.open(QIODevice::WriteOnly) || out.write(data) != data.size() || !out.commit()) {
		out.cancelWriting();
		actions = oldActions;
		save();
		return fail("Could not save the new Stage catalogue. The new scenes and looks were rolled back.");
	}
	for (auto it = selectedAudio.cbegin(); it != selectedAudio.cend(); ++it) {
		if (it.value().isEmpty()) continue;
		if (it.value() == "disabled") { obs_set_output_source(it.key(), nullptr); continue; }
		if (newAudioSources.contains(it.key())) {
			obs_set_output_source(it.key(), newAudioSources.value(it.key()));
		} else {
			OBSSourceAutoRelease current = obs_get_output_source(it.key());
			if (current) {
				OBSDataAutoRelease settings = obs_source_get_settings(current);
				obs_data_set_string(settings, "device_id", it.value().toUtf8().constData());
				obs_source_update(current, settings);
			}
		}
	}
	obs_frontend_save();
	for (obs_source_t *source : createdSources) obs_source_release(source);
	createdSources.clear();
	if (!selected.value("game").toString().isEmpty()) {
		const QString settingsPath = QDir(QFileInfo(storagePath).absolutePath()).absoluteFilePath("../../pulseweaver-ui.ini");
		QSettings uiSettings(settingsPath, QSettings::IniFormat);
		uiSettings.setValue("show/game_capture_uuid", selected.value("game").toString());
		uiSettings.sync();
	}
	editingId = newActions.first().toObject().value("id").toString();
	refreshEditor();
	loadActionIntoEditor(actionByIdentity(editingId));
	emitEvent("motion_catalogue_changed");
	return {{"ok", true}, {"message", "Created " + QString::number(plans.size()) + " stages and " +
		QString::number(newActions.size()) + " looks. Select a stage in Show or edit its framing here."},
		{"stages", int(plans.size())}, {"looks", newActions.size()}};
}

QJsonObject PulseMotionEngine::createShowStages()
{
	if (!originalStoreValid) return {{"ok", false}, {"message", "The protected motion store is unreadable."}};
	struct StagePlan { QString name; QString vertical; QStringList sources; };
	const std::vector<StagePlan> plans{
		{"PW Starting", "STarting", {"lumia startiing", "second facecam", "Chatty", "whodatpalalerts", "follower", "Cheer1", "lumia overlay", "caption", "FullScreen Printer"}},
		{"PW Intermission", "VERT BRB", {"brb scene", "Stream Ended", "second facecam", "FullScreen Printer", "Chatty", "whodatpalalerts", "emotes", "lumia overlay", "caption"}},
		{"PW Hangout", "Vertical Scene", {"second facecam", "FullScreen Printer", "main display", "Chatty", "whodatpalalerts", "lumia overlay", "caption"}},
		{"PW Gameplay", "Vertical Scene", {"Game Capture", "main screen", "second facecam", "FullScreen Printer", "Chatty", "whodatpalalerts", "lumia overlay", "caption"}},
		{"PW Celebration", "Vertical Scene", {"Shouty", "joyfull", "spiner", "second facecam", "FullScreen Printer", "Chatty", "whodatpalalerts", "Cheer1", "emotes", "lumia overlay"}},
	};
	const QString collection = motionCollection();
	if (collection != "og scenes (OBS Import)")
		return {{"ok", false}, {"message", "This show setup is only for the imported og scenes collection in this task instance."}};
	for (const StagePlan &plan : plans) {
		OBSSourceAutoRelease existing = obs_get_source_by_name(plan.name.toUtf8().constData());
		if (existing) return {{"ok", false}, {"message", "A show stage already exists: " + plan.name + ". The existing scene was left intact."}};
	}
	for (const QString &required : {QString("second facecam"), QString("FullScreen Printer"), QString("main display"), QString("Game Capture")}) {
		OBSSourceAutoRelease source = obs_get_source_by_name(required.toUtf8().constData());
		if (!source) return {{"ok", false}, {"message", "Required imported source is missing: " + required}};
	}
	OBSCanvasAutoRelease portraitCanvas = obs_get_canvas_by_name("Pulse Weaver Vertical");
	if (!portraitCanvas) return {{"ok", false}, {"message", "The Pulse Weaver Vertical canvas is missing."}};
	for (const StagePlan &plan : plans) {
		OBSSceneAutoRelease original = obs_canvas_get_scene_by_name(portraitCanvas, plan.vertical.toUtf8().constData());
		if (!original) return {{"ok", false}, {"message", "Required portrait scene is missing: " + plan.vertical}};
		const QString copyName = "PW Vert " + plan.name.mid(3);
		OBSSceneAutoRelease copy = obs_canvas_get_scene_by_name(portraitCanvas, copyName.toUtf8().constData());
		if (copy) return {{"ok", false}, {"message", "A portrait show scene already exists: " + copyName}};
	}
	const QString stagePath = QDir::cleanPath(QDir(QFileInfo(storagePath).absolutePath()).absoluteFilePath("../../pulseweaver-stages.json"));
	QFile stageFile(stagePath);
	if (!stageFile.open(QIODevice::ReadOnly)) return {{"ok", false}, {"message", "Cannot read the Stage catalogue. No scenes were created."}};
	const QJsonDocument stageDocument = QJsonDocument::fromJson(stageFile.readAll());
	stageFile.close();
	if (!stageDocument.isArray()) return {{"ok", false}, {"message", "The Stage catalogue is invalid. No scenes were created."}};
	QJsonArray stages = stageDocument.array();
	for (const QJsonValue &value : stages)
		for (const StagePlan &plan : plans)
			if (value.toObject().value("name").toString() == plan.name)
				return {{"ok", false}, {"message", "A Stage named " + plan.name + " already exists."}};

	struct Box { int source; float x; float y; float w; float h; };
	struct Look { int stage; QString name; int duration; std::vector<Box> boxes; };
	const std::vector<Look> looks{
		{0, "Starting", 1100, {{0,0,0,1,1},{3,0,0,1,1},{4,0,0,1,1},{5,0,0,1,1},{6,0,0,1,1},{7,.15f,.89f,.7f,.1f}}},
		{0, "Going live", 850, {{0,0,0,1,1},{3,0,0,1,1},{4,0,0,1,1},{5,0,0,1,1},{6,0,0,1,1},{7,.15f,.89f,.7f,.1f}}},
		{1, "BRB", 900, {{0,0,0,1,1},{5,0,0,1,1},{6,0,0,1,1},{7,0,0,1,1},{8,.15f,.89f,.7f,.1f}}},
		{1, "Ending", 1200, {{1,0,0,1,1},{4,.75f,.16f,.23f,.67f},{5,0,0,1,1},{6,0,0,1,1},{7,0,0,1,1},{8,.15f,.89f,.7f,.1f}}},
		{1, "Printer break", 850, {{3,0,0,1,1},{2,.04f,.63f,.29f,.32f},{4,.76f,.13f,.22f,.7f},{5,0,0,1,1},{7,0,0,1,1},{8,.15f,.89f,.7f,.1f}}},
		{2, "Facecam + printer", 750, {{0,0,0,1,1},{1,.70f,.05f,.28f,.28f},{3,.76f,.38f,.22f,.49f},{4,0,0,1,1},{5,0,0,1,1},{6,.15f,.89f,.7f,.1f}}},
		{2, "Printer + facecam", 750, {{1,0,0,1,1},{0,.69f,.05f,.29f,.29f},{3,.76f,.40f,.22f,.47f},{4,0,0,1,1},{5,0,0,1,1},{6,.15f,.89f,.7f,.1f}}},
		{2, "Screen share", 850, {{2,0,0,1,1},{0,.04f,.68f,.29f,.28f},{1,.76f,.04f,.22f,.23f},{3,.76f,.33f,.22f,.53f},{4,0,0,1,1},{5,0,0,1,1},{6,.15f,.89f,.7f,.1f}}},
		{3, "Gameplay", 700, {{0,0,0,1,1},{2,.03f,.69f,.28f,.27f},{4,.76f,.13f,.22f,.73f},{5,0,0,1,1},{6,0,0,1,1},{7,.15f,.89f,.7f,.1f}}},
		{3, "Screen activity", 750, {{1,0,0,1,1},{2,.03f,.68f,.28f,.28f},{4,.76f,.13f,.22f,.73f},{5,0,0,1,1},{6,0,0,1,1},{7,.15f,.89f,.7f,.1f}}},
		{3, "Printer activity", 850, {{3,0,0,1,1},{2,.03f,.68f,.28f,.28f},{4,.76f,.13f,.22f,.73f},{5,0,0,1,1},{6,0,0,1,1},{7,.15f,.89f,.7f,.1f}}},
		{4, "Raid welcome", 600, {{0,0,0,1,1},{3,.27f,.17f,.46f,.58f},{5,.76f,.14f,.22f,.7f},{6,0,0,1,1},{7,0,0,1,1},{8,0,0,1,1},{9,0,0,1,1}}},
		{4, "Shoutout", 650, {{1,0,0,1,1},{3,.06f,.49f,.4f,.45f},{5,.76f,.14f,.22f,.7f},{6,0,0,1,1},{7,0,0,1,1},{8,0,0,1,1},{9,0,0,1,1}}},
		{4, "Thank you", 800, {{2,0,0,1,1},{3,.28f,.13f,.44f,.66f},{4,.76f,.04f,.22f,.23f},{5,.76f,.31f,.22f,.55f},{6,0,0,1,1},{7,0,0,1,1},{8,0,0,1,1},{9,0,0,1,1}}},
	};
	QJsonArray newActions;
	for (int stageIndex = 0; stageIndex < int(plans.size()); ++stageIndex) {
		const StagePlan &plan = plans[stageIndex];
		OBSSceneAutoRelease scene = obs_scene_create(plan.name.toUtf8().constData());
		if (!scene) return {{"ok", false}, {"message", "Could not create " + plan.name + "."}};
		const QString portraitName = "PW Vert " + plan.name.mid(3);
		OBSSceneAutoRelease portraitOriginal = obs_canvas_get_scene_by_name(portraitCanvas, plan.vertical.toUtf8().constData());
		OBSSceneAutoRelease portrait = obs_scene_duplicate(portraitOriginal, portraitName.toUtf8().constData(), OBS_SCENE_DUP_REFS);
		if (!portrait) return {{"ok", false}, {"message", "Could not create " + portraitName + "."}};
		for (const QString &oldChat : {QString("chat 3"), QString("Chatty")}) {
			if (OBSSceneItem oldItem = obs_scene_find_source(portrait, oldChat.toUtf8().constData()))
				obs_sceneitem_remove(oldItem);
		}
		OBSSourceAutoRelease portraitChat = obs_get_source_by_name("vert chatty");
		if (!portraitChat) portraitChat = obs_get_source_by_name("Chatty");
		if (portraitChat) {
			OBSSceneItem chatItem = obs_scene_find_source(portrait, obs_source_get_name(portraitChat));
			if (!chatItem) chatItem = motionAddSource(portrait, portraitChat);
			if (chatItem) {
				obs_sceneitem_set_alignment(chatItem, OBS_ALIGN_LEFT | OBS_ALIGN_TOP);
				obs_sceneitem_set_bounds_type(chatItem, OBS_BOUNDS_NONE);
				const bool portraitSource = QString::fromUtf8(obs_source_get_name(portraitChat)) == "vert chatty";
				const vec2 position{0.0f, portraitSource ? 0.0f : 625.0f};
				const vec2 scale{portraitSource ? 1.0f : 0.5625f, portraitSource ? 1.0f : 0.5625f};
				obs_sceneitem_set_pos(chatItem, &position);
				obs_sceneitem_set_scale(chatItem, &scale);
				obs_sceneitem_set_visible(chatItem, true);
			}
		}
		OBSDataAutoRelease portraitSettings = obs_source_get_private_settings(obs_scene_get_source(portrait));
		obs_data_set_string(portraitSettings, "pulseweaver.horizontal_uuid", obs_source_get_uuid(obs_scene_get_source(scene)));
		obs_data_set_bool(portraitSettings, "pulseweaver.follow_horizontal", false);
		obs_data_set_bool(portraitSettings, "pulseweaver.native_vertical", true);
		const float width = float(obs_source_get_width(obs_scene_get_source(scene)));
		const float height = float(obs_source_get_height(obs_scene_get_source(scene)));
		std::vector<OBSSceneItem> items;
		for (const QString &sourceName : plan.sources) {
			OBSSourceAutoRelease source = obs_get_source_by_name(sourceName.toUtf8().constData());
			OBSSceneItem item = source ? OBSSceneItem(obs_scene_add(scene, source)) : OBSSceneItem{};
			items.push_back(item);
			if (item) {
				if (sourceName == "Chatty") {
					Transform chat = capture(item);
					chat.pos = {0, 0}; chat.scale = {1, 1}; chat.bounds = {0, 0};
					chat.boundsType = OBS_BOUNDS_NONE; chat.visible = true;
					apply(item, chat, true);
				} else obs_sceneitem_set_visible(item, false);
			}
		}
		for (const Look &look : looks) {
			if (look.stage != stageIndex) continue;
			QJsonArray targets;
			for (int role = 0; role < int(items.size()); ++role) {
				if (!items[role] || plan.sources[role] == "Chatty") continue;
				Transform transform = capture(items[role]);
				transform.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
				transform.boundsType = OBS_BOUNDS_SCALE_INNER;
				transform.pos = {0, 0}; transform.bounds = {width, height};
				transform.visible = false;
				for (const Box &box : look.boxes) if (box.source == role) {
					transform.pos = {width * box.x, height * box.y};
					transform.bounds = {width * box.w, height * box.h};
					transform.visible = true;
					break;
				}
				targets.append(QJsonObject{{"container", plan.name}, {"itemId", QString::number(obs_sceneitem_get_id(items[role]))},
					{"source", plan.sources[role]}, {"transform", serialize(transform)}});
			}
			newActions.append(QJsonObject{{"version", 1}, {"id", QUuid::createUuid().toString(QUuid::WithoutBraces)},
				{"name", plan.name + " · " + look.name}, {"kind", "layout"}, {"collection", collection},
				{"container", plan.name}, {"policy", "switch"}, {"stage", plan.name}, {"activateScene", true},
				{"durationMs", look.duration}, {"restore", false}, {"items", targets},
				{"summary", "Animate " + plan.name + " into " + look.name + "."}});
		}
		if (newActions.isEmpty()) continue;
		for (const QJsonValue &value : newActions) {
			const QJsonObject candidate = value.toObject();
			if (candidate.value("container") == plan.name) { for (const QJsonValue &entry : candidate.value("items").toArray()) {
				const QJsonObject target = entry.toObject();
				OBSSceneItem item = obs_scene_find_sceneitem_by_id(scene, target.value("itemId").toString().toLongLong());
				if (item) apply(item, deserialize(target.value("transform").toObject()), true);
			} break; }
		}
		QJsonObject assignments;
		for (const QString &provider : {QString("twitch"), QString("youtube"), QString("kick"), QString("recording")}) {
			const QJsonArray excluded = (provider == "youtube" || provider == "kick") ?
				QJsonArray{QString("spotifysound"), QString("spotify")} : QJsonArray{};
			assignments.insert(provider + "_horizontal", QJsonObject{{"canvas", "horizontal"}, {"scene", plan.name}, {"excluded", excluded}});
			assignments.insert(provider + "_vertical", QJsonObject{{"canvas", "vertical"},
				{"scene", portraitName}, {"excluded", excluded}});
		}
		stages.append(QJsonObject{{"name", plan.name}, {"horizontal", plan.name}, {"vertical", portraitName},
			{"horizontalTransition", "fade"}, {"horizontalDurationMs", 500},
			{"verticalTransition", "fade"}, {"verticalDurationMs", 500}, {"assignments", assignments}});
	}
	QSaveFile out(stagePath);
	if (!out.open(QIODevice::WriteOnly)) return {{"ok", false}, {"message", "Could not save the Stage catalogue."}};
	out.write(QJsonDocument(stages).toJson(QJsonDocument::Indented));
	if (!out.commit()) return {{"ok", false}, {"message", "Could not finish saving the Stage catalogue."}};
	for (const QJsonValue &value : newActions) actions.append(value);
	if (!save()) return {{"ok", false}, {"message", "The Stage scenes were created, but motion actions could not be saved."}};
	obs_frontend_save();
	refreshEditor();
	emitEvent("motion_catalogue_changed");
	return {{"ok", true}, {"message", "Created five show stages and 14 animated looks. YouTube and Kick exclude Spotify; Twitch routing is unchanged. Restart this preview to refresh Stage choices."},
		{"stages", int(plans.size())}, {"looks", newActions.size()}};
}

void PulseMotionEngine::createLook(const QString &name, bool duplicate)
{
	QJsonObject action = editorAction();
	if (!duplicate) action.remove("items");
	action.remove("id"); action.insert("kind", "layout"); action.insert("name", name);
	action.insert("restore", false);
	action.insert("durationMs", durationField ? durationField->value() : PulseShow::DefaultMovementDurationMs);
	if (!mainContainer.isEmpty()) action.insert("container", mainContainer);
	loadActionIntoEditor(action);
	if (!duplicate && itemTree) {
		const QSignalBlocker blocker(itemTree);
		for (int row = 0; row < itemTree->topLevelItemCount(); ++row) itemTree->topLevelItem(row)->setCheckState(0, Qt::Checked);
	}
	refreshDraftRows();
	refreshSummary();
	setStatus("Arrange this look in the canvas, then Save. Your live output is unchanged.");
}

void PulseMotionEngine::setStatus(const QString &text, bool error)
{
	if (!statusLabel) return;
	statusLabel->setText(text);
	statusLabel->setStyleSheet(error ? "color:#fb7185" : QString());
}

PulseMotionEngine::Transform PulseMotionEngine::capture(obs_sceneitem_t *item)
{
	Transform value;
	if (!item) return value;
	obs_sceneitem_get_pos(item, &value.pos);
	obs_sceneitem_get_scale(item, &value.scale);
	obs_sceneitem_get_bounds(item, &value.bounds);
	value.rotation = obs_sceneitem_get_rot(item);
	obs_sceneitem_get_crop(item, &value.crop);
	value.boundsType = obs_sceneitem_get_bounds_type(item);
	value.alignment = obs_sceneitem_get_alignment(item);
	value.boundsAlignment = obs_sceneitem_get_bounds_alignment(item);
	value.boundsCrop = obs_sceneitem_get_bounds_crop(item);
	value.visible = obs_sceneitem_visible(item);
	value.locked = obs_sceneitem_locked(item);
	value.order = obs_sceneitem_get_order_position(item);
	return value;
}

QJsonObject PulseMotionEngine::serialize(const Transform &value)
{
	return QJsonObject{{"positionX", value.pos.x}, {"positionY", value.pos.y},
		{"scaleX", value.scale.x}, {"scaleY", value.scale.y}, {"rotation", value.rotation},
		{"boundsWidth", value.bounds.x}, {"boundsHeight", value.bounds.y}, {"boundsType", int(value.boundsType)},
		{"alignment", int(value.alignment)}, {"boundsAlignment", int(value.boundsAlignment)}, {"cropToBounds", value.boundsCrop},
		{"cropLeft", value.crop.left}, {"cropTop", value.crop.top}, {"cropRight", value.crop.right}, {"cropBottom", value.crop.bottom},
		{"visible", value.visible}, {"locked", value.locked}, {"order", value.order}};
}

PulseMotionEngine::Transform PulseMotionEngine::deserialize(const QJsonObject &object)
{
	Transform value;
	const QJsonObject position = jsonObject(object.value("pos"));
	const QJsonObject scale = jsonObject(object.value("scale"));
	const QJsonObject bounds = jsonObject(object.value("bounds"));
	const QJsonObject crop = jsonObject(object.value("crop"));
	value.pos.x = float(finiteNumber(object.value("positionX"), finiteNumber(position.value("x"))));
	value.pos.y = float(finiteNumber(object.value("positionY"), finiteNumber(position.value("y"))));
	value.scale.x = float(finiteNumber(object.value("scaleX"), finiteNumber(scale.value("x"), 1.0)));
	value.scale.y = float(finiteNumber(object.value("scaleY"), finiteNumber(scale.value("y"), 1.0)));
	value.rotation = float(finiteNumber(object.value("rotation"), finiteNumber(object.value("rot"))));
	value.bounds.x = float(finiteNumber(object.value("boundsWidth"), finiteNumber(bounds.value("x"))));
	value.bounds.y = float(finiteNumber(object.value("boundsHeight"), finiteNumber(bounds.value("y"))));
	value.boundsType = obs_bounds_type(object.value("boundsType").toInt(int(OBS_BOUNDS_NONE)));
	value.alignment = uint32_t(object.value("alignment").toInt());
	value.boundsAlignment = uint32_t(object.value("boundsAlignment").toInt());
	value.boundsCrop = object.value("cropToBounds").toBool();
	value.crop.left = int(finiteNumber(object.value("cropLeft"), finiteNumber(crop.value("left"))));
	value.crop.top = int(finiteNumber(object.value("cropTop"), finiteNumber(crop.value("top"))));
	value.crop.right = int(finiteNumber(object.value("cropRight"), finiteNumber(crop.value("right"))));
	value.crop.bottom = int(finiteNumber(object.value("cropBottom"), finiteNumber(crop.value("bottom"))));
	value.visible = object.value("visible").toBool(object.value("enabled").toBool(true));
	value.locked = object.value("locked").toBool();
	value.order = object.value("order").toInt(object.value("sceneItemIndex").toInt());
	return value;
}

PulseMotionEngine::Transform PulseMotionEngine::interpolate(const Transform &from, const Transform &to, double progress)
{
	const double t = smoothStep(progress);
	auto between = [t](double a, double b) { return float(a + (b - a) * t); };
	Transform value = from;
	value.pos = {between(from.pos.x, to.pos.x), between(from.pos.y, to.pos.y)};
	value.scale = {between(from.scale.x, to.scale.x), between(from.scale.y, to.scale.y)};
	value.bounds = {between(from.bounds.x, to.bounds.x), between(from.bounds.y, to.bounds.y)};
	value.rotation = between(from.rotation, to.rotation);
	value.crop.left = int(std::lround(between(from.crop.left, to.crop.left)));
	value.crop.top = int(std::lround(between(from.crop.top, to.crop.top)));
	value.crop.right = int(std::lround(between(from.crop.right, to.crop.right)));
	value.crop.bottom = int(std::lround(between(from.crop.bottom, to.crop.bottom)));
	if (progress >= 1.0) value = to;
	return value;
}

PulseMotionEngine::Transform PulseMotionEngine::transitionFrame(const Transform &from, const Transform &to, double progress, float canvasWidth)
{
	Transform entrance = from, exit = to;
	if (from.visible != to.visible && canvasWidth > 0) {
		if (to.visible) {
			entrance = to;
			entrance.pos.x = to.pos.x - canvasWidth;
		} else {
			exit = from;
			exit.pos.x = from.pos.x + canvasWidth;
		}
	}
	return interpolate(entrance, exit, progress);
}

PulseMotionEngine::Transform PulseMotionEngine::visualTransform(const Transform &value, uint32_t sourceWidth, uint32_t sourceHeight)
{
	// Resolve bounds and their implicit crop into one raw-scale representation.
	// This follows libobs' bounds/alignment rules, including its integer crop
	// rounding. Interpolation can then cross bounds modes without switching the
	// meaning of its scale/size on the last frame. Saved endpoints stay intact.
	Transform result = value;
	const int croppedWidth = int(sourceWidth) - value.crop.left - value.crop.right;
	const int croppedHeight = int(sourceHeight) - value.crop.top - value.crop.bottom;
	if (croppedWidth <= 0 || croppedHeight <= 0 || !std::isfinite(value.scale.x) ||
	    !std::isfinite(value.scale.y) || value.scale.x == 0 || value.scale.y == 0)
		return result;
	vec2 scale = value.scale, origin{};
	int width = croppedWidth, height = croppedHeight;
	auto align = [](vec2 &v, uint32_t alignment, int cx, int cy) {
		if (alignment & OBS_ALIGN_RIGHT) v.x += float(cx);
		else if (!(alignment & OBS_ALIGN_LEFT)) v.x += float(cx / 2);
		if (alignment & OBS_ALIGN_BOTTOM) v.y += float(cy);
		else if (!(alignment & OBS_ALIGN_TOP)) v.y += float(cy / 2);
	};
	if (value.boundsType != OBS_BOUNDS_NONE) {
		if (value.bounds.x <= 0 || value.bounds.y <= 0)
			return result;
		float drawnWidth = float(width) * std::abs(scale.x), drawnHeight = float(height) * std::abs(scale.y);
		obs_bounds_type type = value.boundsType;
		if (type == OBS_BOUNDS_MAX_ONLY && (drawnWidth > value.bounds.x || drawnHeight > value.bounds.y))
			type = OBS_BOUNDS_SCALE_INNER;
		if (type == OBS_BOUNDS_SCALE_INNER || type == OBS_BOUNDS_SCALE_OUTER) {
			bool useWidth = value.bounds.x / value.bounds.y < drawnWidth / drawnHeight;
			if (type == OBS_BOUNDS_SCALE_OUTER) useWidth = !useWidth;
			const float factor = useWidth ? value.bounds.x / drawnWidth : value.bounds.y / drawnHeight;
			scale.x *= factor; scale.y *= factor;
		} else if (type == OBS_BOUNDS_SCALE_TO_WIDTH) {
			const float factor = value.bounds.x / drawnWidth; scale.x *= factor; scale.y *= factor;
		} else if (type == OBS_BOUNDS_SCALE_TO_HEIGHT) {
			const float factor = value.bounds.y / drawnHeight; scale.x *= factor; scale.y *= factor;
		} else if (type == OBS_BOUNDS_STRETCH) {
			scale.x = std::copysign(value.bounds.x / float(width), scale.x);
			scale.y = std::copysign(value.bounds.y / float(height), scale.y);
		}
		drawnWidth = float(width) * scale.x; drawnHeight = float(height) * scale.y;
		const float widthDifference = value.bounds.x - std::abs(drawnWidth);
		const float heightDifference = value.bounds.y - std::abs(drawnHeight);
		align(origin, value.boundsAlignment, int(-widthDifference), int(-heightDifference));
		const bool boundsCrop = value.boundsCrop && (value.boundsType == OBS_BOUNDS_SCALE_OUTER ||
			value.boundsType == OBS_BOUNDS_SCALE_TO_WIDTH || value.boundsType == OBS_BOUNDS_SCALE_TO_HEIGHT);
		if (boundsCrop && (widthDifference < -0.1f || heightDifference < -0.1f)) {
			const bool cropWidth = widthDifference < -0.1f;
			const bool flipped = cropWidth ? drawnWidth < 0 : drawnHeight < 0;
			const float difference = cropWidth ? widthDifference : heightDifference;
			const float axisScale = cropWidth ? scale.x : scale.y;
			float cropOrigin = cropWidth ? origin.x : origin.y;
			const uint32_t mask = cropWidth ? OBS_ALIGN_LEFT | OBS_ALIGN_RIGHT : OBS_ALIGN_TOP | OBS_ALIGN_BOTTOM;
			const uint32_t alignment = value.boundsAlignment & mask;
			const float overdraw = std::abs(difference / axisScale);
			const float leading = alignment & (OBS_ALIGN_TOP | OBS_ALIGN_LEFT) ? 0 :
				(alignment & (OBS_ALIGN_BOTTOM | OBS_ALIGN_RIGHT) ? overdraw : overdraw / 2);
			const float trailing = overdraw - leading;
			int leadingCrop, trailingCrop;
			if (flipped) {
				if (alignment == OBS_ALIGN_CENTER) cropOrigin *= 2;
				else if (alignment & (OBS_ALIGN_TOP | OBS_ALIGN_LEFT)) cropOrigin -= difference;
				trailingCrop = int(std::round(leading)); leadingCrop = int(std::round(trailing));
			} else {
				cropOrigin = 0;
				trailingCrop = int(std::round(trailing)); leadingCrop = int(std::round(leading));
			}
			if (cropWidth) {
				result.crop.left += leadingCrop; result.crop.right += trailingCrop; origin.x = cropOrigin;
			} else {
				result.crop.top += leadingCrop; result.crop.bottom += trailingCrop; origin.y = cropOrigin;
			}
		}
		origin.x += drawnWidth < 0 ? drawnWidth : 0;
		origin.y += drawnHeight < 0 ? drawnHeight : 0;
		width = int(value.bounds.x); height = int(value.bounds.y);
	} else {
		width = int(uint32_t(float(width) * scale.x)); height = int(uint32_t(float(height) * scale.y));
	}
	align(origin, value.alignment, width, height);
	matrix4 draw{};matrix4_identity(&draw);
	matrix4_scale3f(&draw,&draw,scale.x,scale.y,1);
	matrix4_translate3f(&draw,&draw,-origin.x,-origin.y,0);
	matrix4_rotate_aa4f(&draw,&draw,0,0,1,RAD(value.rotation));
	matrix4_translate3f(&draw,&draw,value.pos.x,value.pos.y,0);
	result.pos={draw.t.x,draw.t.y};
	result.scale = scale;
	result.bounds = {};
	result.boundsType = OBS_BOUNDS_NONE;
	result.boundsAlignment = 0;
	result.boundsCrop = false;
	result.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
	return result;
}

bool PulseMotionEngine::usesReflow(const QJsonObject &action)
{
	return action.value("kind").toString() == "layout" && action.value("motionStyle").toString() != "legacy";
}

PulseMotionEngine::Transform PulseMotionEngine::coverageTransform(const Transform &value, uint32_t sourceWidth, uint32_t sourceHeight)
{
	Transform result = visualTransform(value, sourceWidth, sourceHeight);
	if (result.boundsType != OBS_BOUNDS_NONE || result.rotation != 0 || result.scale.x <= 0 || result.scale.y <= 0) {
		// Coverage choreography requires an axis-aligned, positive rectangle.
		// Never mistake unsupported geometry's original bounds for that rectangle.
		result.boundsType = OBS_BOUNDS_NONE;
		result.bounds = {};
		return result;
	}
	result.bounds = {float(int(sourceWidth)-result.crop.left-result.crop.right)*result.scale.x,
		float(int(sourceHeight)-result.crop.top-result.crop.bottom)*result.scale.y};
	result.boundsType = OBS_BOUNDS_STRETCH;
	return result;
}

PulseMotionEngine::Transform PulseMotionEngine::blendVisual(const Transform &from, const Transform &to, double progress, uint32_t width, uint32_t height)
{
	if (progress <= 0) return from;
	if (progress >= 1) return to;
	const Transform start = visualTransform(from,width,height), finish = visualTransform(to,width,height);
	const double p = std::clamp(progress,0.0,1.0);
	const double t = p*p*p*(p*(p*6.0-15.0)+10.0);
	auto between = [t](double a,double b) { return float(a+(b-a)*t); };
	Transform result = start;
	result.pos = {between(start.pos.x,finish.pos.x),between(start.pos.y,finish.pos.y)};
	result.rotation = between(start.rotation,finish.rotation);
	result.crop.left = int(std::lround(between(start.crop.left,finish.crop.left)));
	result.crop.right = int(std::lround(between(start.crop.right,finish.crop.right)));
	result.crop.top = int(std::lround(between(start.crop.top,finish.crop.top)));
	result.crop.bottom = int(std::lround(between(start.crop.bottom,finish.crop.bottom)));
	// Interpolate the visible rectangle, not scale and crop independently;
	// otherwise a changing portrait crop can briefly open a background seam.
	const float visibleWidth = between((int(width)-start.crop.left-start.crop.right)*start.scale.x,
		(int(width)-finish.crop.left-finish.crop.right)*finish.scale.x);
	const float visibleHeight = between((int(height)-start.crop.top-start.crop.bottom)*start.scale.y,
		(int(height)-finish.crop.top-finish.crop.bottom)*finish.scale.y);
	result.scale.x = visibleWidth / float(std::max(1,int(width)-result.crop.left-result.crop.right));
	result.scale.y = visibleHeight / float(std::max(1,int(height)-result.crop.top-result.crop.bottom));
	result.visible = from.visible || to.visible;
	return result;
}

PulseMotionEngine::Transform PulseMotionEngine::reflowFrame(const Track &track, double progress, float canvasWidth, float canvasHeight)
{
	const Transform &from = track.from, &to = track.target;
	if (progress >= 1.0) return to;
	if (!from.visible && !to.visible) return from;
	// Alerts, chat and other unchanged artwork must not subtly drift or zoom
	// merely because the cameras are reflowing underneath them.
	const bool sameGeometry = from.pos.x == to.pos.x && from.pos.y == to.pos.y &&
		from.scale.x == to.scale.x && from.scale.y == to.scale.y && from.bounds.x == to.bounds.x &&
		from.bounds.y == to.bounds.y && from.rotation == to.rotation && from.crop.left == to.crop.left &&
		from.crop.right == to.crop.right && from.crop.top == to.crop.top && from.crop.bottom == to.crop.bottom &&
		from.boundsType == to.boundsType && from.alignment == to.alignment &&
		from.boundsAlignment == to.boundsAlignment && from.boundsCrop == to.boundsCrop;
	if (sameGeometry && from.visible == to.visible) return from;
	obs_source_t *source = obs_sceneitem_get_source(track.item);
	const uint32_t width = obs_source_get_width(source), height = obs_source_get_height(source);
	Transform start = visualTransform(from, width, height), finish = visualTransform(to, width, height);
	if (start.boundsType != OBS_BOUNDS_NONE || finish.boundsType != OBS_BOUNDS_NONE)
		return transitionFrame(from, to, progress, canvasWidth);
	const size_t seed = qHash(track.sourceUuid.isEmpty() ? track.sourceName : track.sourceUuid);
	const double delay = double(seed % 3) * 0.035;
	const double phase = std::clamp((progress - delay) / (1.0 - delay), 0.0, 1.0);
	const double t = phase * phase * phase * (phase * (phase * 6.0 - 15.0) + 10.0);
	auto park = [width, height, canvasWidth, canvasHeight, seed](Transform frame, bool entering) {
		const float oldWidth = float(int(width) - frame.crop.left - frame.crop.right) * frame.scale.x;
		const float oldHeight = float(int(height) - frame.crop.top - frame.crop.bottom) * frame.scale.y;
		const float factor = entering ? 0.78f : 0.86f;
		matrix4 rotation{};matrix4_identity(&rotation);matrix4_rotate_aa4f(&rotation,&rotation,0,0,1,RAD(frame.rotation));
		const float cosine=rotation.x.x,sine=rotation.x.y;
		const float centerX = frame.pos.x+(oldWidth*cosine-oldHeight*sine)/2;
		const float centerY = frame.pos.y+(oldWidth*sine+oldHeight*cosine)/2;
		frame.scale.x *= factor; frame.scale.y *= factor;
		const float w = oldWidth * factor, h = oldHeight * factor;
		frame.pos.x = centerX-(w*cosine-h*sine)/2;
		frame.pos.y = centerY-(w*sine+h*cosine)/2;
		const float xs[]{frame.pos.x,frame.pos.x+w*cosine,frame.pos.x-h*sine,frame.pos.x+w*cosine-h*sine};
		const float ys[]{frame.pos.y,frame.pos.y+w*sine,frame.pos.y+h*cosine,frame.pos.y+w*sine+h*cosine};
		const float left=*std::min_element(xs,xs+4),right=*std::max_element(xs,xs+4);
		const float top=*std::min_element(ys,ys+4),bottom=*std::max_element(ys,ys+4);
		const float margin = std::max(24.0f, std::min(canvasWidth, canvasHeight) * 0.04f);
		if (canvasHeight > canvasWidth * 1.2f && (centerY < canvasHeight * 0.34f || centerY > canvasHeight * 0.66f))
			frame.pos.y += centerY < canvasHeight / 2 ? -bottom-margin : canvasHeight+margin-top;
		else if (centerX < canvasWidth * 0.42f || centerX > canvasWidth * 0.58f)
			frame.pos.x += centerX < canvasWidth / 2 ? -right-margin : canvasWidth+margin-left;
		else if (seed & 1)
			frame.pos.y += centerY < canvasHeight / 2 ? -bottom-margin : canvasHeight+margin-top;
		else
			frame.pos.x += entering ? -right-margin : canvasWidth+margin-left;
		frame.visible = true;
		return frame;
	};
	if (!from.visible && to.visible) start = park(finish, true);
	if (from.visible && !to.visible) finish = park(start, false);
	if (progress <= 0.0 && from.visible && to.visible) return from;
	Transform frame = blendVisual(start,finish,phase,width,height);
	const float dx = finish.pos.x - start.pos.x, dy = finish.pos.y - start.pos.y;
	const float distance = std::hypot(dx, dy);
	if (distance > 1 && canvasWidth > 0 && canvasHeight > 0) {
		const double wave = std::sin(3.14159265358979323846 * t);
		const float arc = float(wave) * std::min(distance * 0.06f, std::min(canvasWidth, canvasHeight) * 0.035f) * ((seed & 1) ? 1 : -1);
		frame.pos.x -= dy / distance * arc; frame.pos.y += dx / distance * arc;
	}
	frame.visible = from.visible || to.visible;
	return frame;
}

namespace {
// Permute only the current slots belonging to this Look. Saved absolute
// indices predate sources inserted between the controlled layers.
void orderLookLayers(obs_scene_t *scene, const QHash<obs_sceneitem_t *, qint64> &orders)
{
	if (!scene || orders.size() < 2) return;
	auto stack = motionItems(scene);
	std::vector<obs_sceneitem_t *> selected;
	for (auto *item : stack)
		if (orders.contains(item)) selected.push_back(item);
	std::stable_sort(selected.begin(), selected.end(), [&](auto *a, auto *b) {
		return orders.value(a) < orders.value(b);
	});
	auto next = selected.begin();
	for (auto &item : stack)
		if (orders.contains(item)) item = *next++;
	obs_scene_reorder_items(scene, stack.data(), stack.size());
}
}

void PulseMotionEngine::applyTracks(const std::vector<Track> &tracks, Transform Track::*frame)
{
	QHash<obs_scene_t *, QHash<obs_sceneitem_t *, qint64>> orders;
	for (const Track &track : tracks) {
		if (!track.item) continue;
		obs_scene_t *scene = obs_sceneitem_get_scene(track.item);
		if (!scene) continue;
		const Transform &value = track.*frame;
		apply(track.item, value, true, false);
		orders[scene].insert(track.item.Get(), value.order);
	}
	for (auto it = orders.cbegin(); it != orders.cend(); ++it)
		orderLookLayers(it.key(), it.value());
}

void PulseMotionEngine::moveInLook(const Execution &execution, obs_sceneitem_t *item, int order)
{
	obs_scene_t *scene = obs_sceneitem_get_scene(item);
	if (!scene) return;
	const int current = obs_sceneitem_get_order_position(item);
	if (current == order) return;
	QHash<obs_sceneitem_t *, qint64> orders;
	for (const Track &track : execution.tracks) {
		if (!track.item || obs_sceneitem_get_scene(track.item) != scene) continue;
		const int position = obs_sceneitem_get_order_position(track.item);
		// Include the destination when moving up or down past another layer.
		orders.insert(track.item.Get(), qint64(position) * 2);
	}
	orders.insert(item, qint64(order) * 2 + (current < order ? 1 : -1));
	orderLookLayers(scene, orders);
}

void PulseMotionEngine::apply(obs_sceneitem_t *item, const Transform &value, bool finalFrame, bool setOrder)
{
	if (!item) return;
	obs_sceneitem_defer_update_begin(item);
	// Outgoing layers must be hidden before their parked final transform is set.
	if (finalFrame && !value.visible) obs_sceneitem_set_visible(item, false);
	obs_sceneitem_set_pos(item, &value.pos);
	obs_sceneitem_set_scale(item, &value.scale);
	obs_sceneitem_set_rot(item, value.rotation);
	obs_sceneitem_set_crop(item, &value.crop);
	obs_sceneitem_set_bounds_type(item, value.boundsType);
	obs_sceneitem_set_bounds_alignment(item, value.boundsAlignment);
	obs_sceneitem_set_bounds_crop(item, value.boundsCrop);
	obs_sceneitem_set_bounds(item, &value.bounds);
	obs_sceneitem_set_alignment(item, value.alignment);
	if (finalFrame) {
		if (setOrder) obs_sceneitem_set_order_position(item, value.order);
		if (value.visible) obs_sceneitem_set_visible(item, true);
		obs_sceneitem_set_locked(item, value.locked);
	}
	obs_sceneitem_defer_update_end(item);
}

PulseMotionEngine::Transform PulseMotionEngine::punchTarget(obs_sceneitem_t *item, const Transform &original,
									 double zoom, double focusX, double focusY)
{
	Transform target = original;
	obs_source_t *source = item ? obs_sceneitem_get_source(item) : nullptr;
	const int width = source ? int(obs_source_get_width(source)) : 0;
	const int height = source ? int(obs_source_get_height(source)) : 0;
	const int visibleWidth = width - original.crop.left - original.crop.right;
	const int visibleHeight = height - original.crop.top - original.crop.bottom;
	if (width <= 0 || height <= 0 || visibleWidth <= 0 || visibleHeight <= 0)
		return target;
	zoom = std::clamp(zoom, 1.0, 4.0);
	focusX = std::clamp(focusX, 0.0, 1.0);
	focusY = std::clamp(focusY, 0.0, 1.0);
	if (original.scale.x < 0) focusX = 1.0 - focusX;
	if (original.scale.y < 0) focusY = 1.0 - focusY;
	const int targetWidth = std::max(1, int(std::lround(visibleWidth / zoom)));
	const int targetHeight = std::max(1, int(std::lround(visibleHeight / zoom)));
	const int horizontal = visibleWidth - targetWidth;
	const int vertical = visibleHeight - targetHeight;
	target.crop.left = original.crop.left + int(std::lround(horizontal * focusX));
	target.crop.right = width - target.crop.left - targetWidth;
	target.crop.top = original.crop.top + int(std::lround(vertical * focusY));
	target.crop.bottom = height - target.crop.top - targetHeight;
	if (original.boundsType == OBS_BOUNDS_NONE) {
		target.scale.x = original.scale.x * float(visibleWidth) / float(targetWidth);
		target.scale.y = original.scale.y * float(visibleHeight) / float(targetHeight);
	}
	return target;
}

OBSSceneItem PulseMotionEngine::resolveItem(const QString &container, qint64 itemId, const QString &sourceName, bool recursive,
							 const QString &sourceUuid) const
{
	QString resolvedContainer = container;
	OBSSourceAutoRelease owner;
	if (resolvedContainer.isEmpty()) {
		owner = obs_frontend_get_current_scene();
		resolvedContainer = owner ? QString::fromUtf8(obs_source_get_name(owner)) : QString();
	} else {
		owner = motionSource(resolvedContainer);
	}
	obs_scene_t *scene = owner ? obs_scene_from_source(owner) : nullptr;
	if (!scene && owner) scene = obs_group_from_source(owner);
	if (!scene) return {};
	OBSSceneItem item = itemId > 0 ? PulseRuntimeSafety::findSceneItemById(scene, itemId) : OBSSceneItem{};
	// The scene-item ID is stable across a source rename. A recorded UUID guards
	// against an ID being reused for a different source after scene editing.
	if (item && !sourceUuid.isEmpty() && QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item))) != sourceUuid)
		item = nullptr;
	if (!item && !sourceUuid.isEmpty()) {
		item = PulseRuntimeSafety::findSceneItemByUuid(scene, sourceUuid.toUtf8().constData(), recursive);
	}
	if (item) return item;
	if (!item && !sourceName.isEmpty()) {
		if (recursive) {
			item = PulseRuntimeSafety::findSceneItem(scene, sourceName.toUtf8().constData());
		} else {
			struct Search { QByteArray name; OBSSceneItem result; } search{sourceName.toUtf8(), {}};
			obs_scene_enum_items(scene, [](obs_scene_t *, obs_sceneitem_t *candidate, void *data) {
				auto &search = *static_cast<Search *>(data);
				if (search.name == obs_source_get_name(obs_sceneitem_get_source(candidate))) search.result = candidate;
				return !search.result;
			}, &search);
			item = search.result;
		}
	}
	if (item && !sourceUuid.isEmpty() &&
		QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item))) != sourceUuid)
		item = nullptr;
	return item;
}

QComboBox *PulseMotionEngine::stageSelector() const
{
	QWidget *window = static_cast<QWidget *>(obs_frontend_get_main_window());
	return window ? window->findChild<QComboBox *>("PulseWeaverStageSelector") : nullptr;
}

QString PulseMotionEngine::activeStageName() const
{
	QComboBox *selector = stageSelector();
	return selector ? rawStageName(selector, selector->currentIndex()) : QString();
}

int PulseMotionEngine::findStage(const QString &name) const
{
	QComboBox *selector = stageSelector();
	if (!selector) return -1;
	for (int index = 0; index < selector->count(); ++index)
		if (rawStageName(selector, index).compare(name, Qt::CaseInsensitive) == 0) return index;
	return -1;
}

void PulseMotionEngine::switchStage(int index)
{
	if (QComboBox *selector = stageSelector()) {
		if (index == selector->currentIndex()) return;
		expectedStageIndex = index;
		selector->setCurrentIndex(index);
	}
}

int PulseMotionEngine::stageReadinessDelay(const QJsonObject &action) const
{
	QComboBox *selector = stageSelector();
	const int row = selector ? findStage(action.value("stage").toString()) : -1;
	if (row < 0) return 0;
	const QJsonObject stage = QJsonDocument::fromJson(selector->itemData(row).toString().toUtf8()).object();
	const int fallback = stage.value("durationMs").toInt(500);
	const int horizontal = stage.value("horizontalTransition").toString("fade") == "cut" ? 0 :
		stage.value("horizontalDurationMs").toInt(fallback);
	const int vertical = stage.value("verticalTransition").toString("fade") == "cut" ? 0 :
		stage.value("verticalDurationMs").toInt(fallback);
	return std::clamp(std::max(horizontal, vertical) + 100, 100, 5200);
}

bool PulseMotionEngine::prepareExecution(Execution &execution, QString &error)
{
	const QJsonObject action = execution.action;
	char *collection = obs_frontend_get_current_scene_collection();
	const QString currentCollection = QString::fromUtf8(collection ? collection : "");
	bfree(collection);
	if (action.contains("collection") && action.value("collection").toString() != currentCollection) {
		error = "This look belongs to another scene collection. Switch to its collection first.";
		return false;
	}

	const QString policy = action.value("policy").toString("switch");
	const QString assignedStage = action.value("stage").toString();
	if ((policy == "switch" || policy == "only") && findStage(assignedStage) < 0) {
		error = "Stage “" + assignedStage + "” no longer exists. Choose an existing Stage and save the action again.";
		return false;
	}
	if (policy == "only" && activeStageName().compare(assignedStage, Qt::CaseInsensitive) != 0) {
		error = "This action only runs on “" + assignedStage + "”. The current Stage was left unchanged.";
		return false;
	}
	execution.previousStage = activeStageName();
	execution.actionStage = policy == "current" ? execution.previousStage : assignedStage;
	execution.durationMs = std::clamp(action.value("durationMs").toInt(action.value("kind") == "punch" ? 250 : PulseShow::DefaultMovementDurationMs), 0, 15000);
	const QString kind = action.value("kind").toString();
	if (kind == "punch") {
		QString container = action.value("container").toString();
		if (policy == "current") container.clear();
		const qint64 itemId = policy == "current" ? 0 : action.value("itemId").toString().toLongLong();
		const QString sourceName = action.value("source").toString();
		OBSSceneItem item = resolveItem(container, itemId, sourceName, true, action.value("sourceUuid").toString());
		if (!item) {
			error = "“" + sourceName + "” was not found where this action expects it. Nothing was changed.";
			return false;
		}
		Track track;
		track.container = container;
		track.sourceName = QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(item)));
		track.sourceUuid = QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item)));
		track.itemId = obs_sceneitem_get_id(item);
		track.item = item;
		track.baseline = track.from = capture(item);
		track.target = punchTarget(item, track.baseline, action.value("zoomPercent").toDouble(150.0) / 100.0,
			action.value("focusX").toDouble(0.5), action.value("focusY").toDouble(0.42));
		execution.tracks.push_back(std::move(track));
	} else if (kind == "layout") {
		QJsonArray targets=action.value("items").toArray();
		const auto recipe=action.value("templateId").toString();
		if (recipe.startsWith("guided-") || recipe.startsWith("select-"))
			targets=PulseShow::orderedSetupTargets(targets);
		for (const QJsonValue &value : targets) {
			const QJsonObject saved = value.toObject();
			const QString container = saved.value("container").toString(action.value("container").toString());
			const qint64 itemId = saved.value("itemId").toString().toLongLong();
			const QString sourceName = saved.value("source").toString();
			OBSSceneItem item = resolveItem(container, itemId, sourceName, false, saved.value("sourceUuid").toString());
			if (!item) {
				error = "Layout source “" + sourceName + "” is missing from “" + container + "”. Nothing was changed.";
				return false;
			}
			Track track;
			track.container = container;
			track.sourceName = QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(item)));
			track.sourceUuid = QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item)));
			track.graphic = saved.value("graphic").toBool() ||
				motionGraphicSwitch(sourceName, obs_sceneitem_get_source(item));
			track.itemId = obs_sceneitem_get_id(item);
			track.item = item;
			track.baseline = track.from = capture(item);
			track.target = savedTransformForSource(saved, obs_sceneitem_get_source(item));
			execution.tracks.push_back(std::move(track));
		}
		std::stable_sort(execution.tracks.begin(), execution.tracks.end(), [](const auto &a, const auto &b) { return a.target.order < b.target.order; });
		if (execution.tracks.empty()) {
			error = "This layout has no controlled sources. Edit it and tick at least one source.";
			return false;
		}
	} else {
		error = "This imported action type is not executable yet. Review or remove it in Motion.";
		return false;
	}
	return true;
}


namespace {
QString motionCollection()
{
	char *name = obs_frontend_get_current_scene_collection();
	const QString result = QString::fromUtf8(name ? name : "");
	bfree(name);
	return result;
}
}

QJsonObject PulseMotionEngine::currentLookScope() const
{
	OBSSourceAutoRelease horizontal = obs_frontend_get_current_scene();
	OBSCanvasAutoRelease canvas = obs_get_canvas_by_name("Pulse Weaver Vertical");
	OBSSourceAutoRelease vertical = canvas ? obs_canvas_get_channel(canvas, 0) : nullptr;
	if (vertical && obs_source_get_type(vertical) == OBS_SOURCE_TYPE_TRANSITION)
		vertical = obs_transition_get_active_source(vertical);
	QComboBox *selector = stageSelector();
	const QJsonObject assignment = selector ?
		QJsonDocument::fromJson(selector->currentData().toString().toUtf8()).object() : QJsonObject{};
	const QString horizontalName = assignment.value("horizontal").toString();
	const QString verticalName = assignment.value("vertical").toString();
	// A manual Program scene change may leave the Stage picker unchanged.
	if ((!horizontalName.isEmpty() && (!horizontal || horizontalName != QString::fromUtf8(obs_source_get_name(horizontal)))) ||
	    (!verticalName.isEmpty() && (!vertical || verticalName != QString::fromUtf8(obs_source_get_name(vertical)))))
		return {};
	return {
		{"collection", motionCollection()},
		{"stage", selector ? rawStageName(selector, selector->currentIndex()) : QString()},
		{"horizontal", horizontal ? QString::fromUtf8(obs_source_get_uuid(horizontal)) : QString()},
		{"vertical", vertical ? QString::fromUtf8(obs_source_get_uuid(vertical)) : QString()},
	};
}

QJsonValue PulseMotionEngine::activeLookJson() const
{
	if (appliedLookRecord.isEmpty() || appliedLookRecord.value("scope").toObject() != currentLookScope())
		return QJsonValue::Null;
	const QString id = appliedLookRecord.value("id").toString();
	const QJsonObject action = actionByIdentity(id);
	if (id.isEmpty() || action.value("id").toString() != id ||
		action.value("kind") != "layout" || action.value("draft").toBool())
		return QJsonValue::Null;
	return QJsonObject{{"id", action.value("id")}, {"name", action.value("name")},
		{"stage", appliedLookRecord.value("scope").toObject().value("stage")}};
}

void PulseMotionEngine::setAppliedLook(QJsonObject record)
{
	appliedLookRecord = std::move(record);
	validateAppliedLook();
}

void PulseMotionEngine::validateAppliedLook()
{
	const QJsonValue current = activeLookJson();
	if (current.isNull()) {
		appliedLookRecord = {};
		lookValidationTimer.stop();
	} else if (!lookValidationTimer.isActive()) {
		lookValidationTimer.start();
	}
	if (publishedAppliedLook == current)
		return;
	publishedAppliedLook = current;
	const QJsonObject look = current.toObject();
	if (auto *window = static_cast<QWidget *>(obs_frontend_get_main_window())) {
		window->setProperty("pulseWeaverActiveLookId", look.value("id").toString());
		window->setProperty("pulseWeaverActiveLookStage", look.value("stage").toString());
		window->setProperty("pulseWeaverActiveLookName", look.value("name").toString());
	}
	emitEvent("active_look_changed", {{"activeLook", current}});
}

void PulseMotionEngine::saveAppliedLook(obs_data_t *data, bool saving, void *context)
{
	auto *self = static_cast<PulseMotionEngine *>(context);
	constexpr const char *key = "pulse_weaver_applied_look";
	if (saving) {
		if (self->active || self->activeLookJson().isNull()) {
			obs_data_erase(data, key);
			return;
		}
		const QByteArray json = QJsonDocument(self->appliedLookRecord).toJson(QJsonDocument::Compact);
		OBSDataAutoRelease record = obs_data_create_from_json(json.constData());
		obs_data_set_obj(data, key, record);
		return;
	}
	OBSDataAutoRelease record = obs_data_get_obj(data, key);
	self->pendingAppliedLook = record ? QJsonDocument::fromJson(obs_data_get_json(record)).object() : QJsonObject{};
}

bool PulseMotionEngine::preserveOriginals(const Execution &execution, QString &error)
{
	if (!originalStoreValid) { error = "Original scene storage is unreadable. Output was not changed."; return false; }
	const QString collection = motionCollection();
	const QJsonArray before = originals;
	const QJsonObject beforeScene = originalScenes;
	if (!originalScenes.contains(collection)) {
		OBSSourceAutoRelease current = obs_frontend_get_current_scene();
		OBSCanvasAutoRelease canvas = obs_get_canvas_by_name("Pulse Weaver Vertical");
		OBSSourceAutoRelease portrait = canvas ? obs_canvas_get_channel(canvas, 0) : nullptr;
		if (portrait && obs_source_get_type(portrait) == OBS_SOURCE_TYPE_TRANSITION)
			portrait = obs_transition_get_active_source(portrait);
		if (current) originalScenes.insert(collection, QJsonObject{
			{"scene", QString::fromUtf8(obs_source_get_uuid(current))}, {"stage", activeStageName()},
			{"portrait", portrait ? QString::fromUtf8(obs_source_get_uuid(portrait)) : QString()}});
	}
	for (const Track &track : execution.tracks) {
		obs_scene_t *scene = obs_sceneitem_get_scene(track.item);
		obs_source_t *owner = scene ? obs_scene_get_source(scene) : nullptr;
		if (!owner) { error = "Cannot protect the original scene. Output was not changed."; return false; }
		const QString uuid = QString::fromUtf8(obs_source_get_uuid(owner));
		bool known = false;
		for (const auto &value : originals) {
			const auto saved = value.toObject();
			if (saved.value("collection").toString() == collection && saved.value("uuid").toString() == uuid) { known = true; break; }
		}
		if (known) continue;
		QJsonArray items;
		for (auto *item : motionItems(scene))
			items.append(QJsonObject{{"itemId", QString::number(obs_sceneitem_get_id(item))},
				{"sourceUuid", QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item)))},
				{"source", QString::fromUtf8(obs_source_get_name(obs_sceneitem_get_source(item)))},
				{"transform", serialize(capture(item))}});
		originals.append(QJsonObject{{"collection", collection}, {"uuid", uuid},
			{"container", QString::fromUtf8(obs_source_get_name(owner))}, {"items", items},
			{"capturedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}});
	}
	if (!save()) { originals = before; originalScenes = beforeScene; error = "Could not persist the original scene. Output was not changed."; return false; }
	return true;
}

QJsonObject PulseMotionEngine::restoreOriginals()
{
	struct Restore { OBSSceneItem item; Transform transform; };
	std::vector<Restore> restore;
	std::vector<OBSSceneItem> additions;
	for (const auto &value : originals) {
		const auto saved = value.toObject();
		if (saved.value("collection").toString() != motionCollection()) continue;
		OBSSourceAutoRelease source = obs_get_source_by_uuid(saved.value("uuid").toString().toUtf8().constData());
		obs_scene_t *scene = source ? obs_scene_from_source(source) : nullptr;
		if (!scene && source) scene = obs_group_from_source(source);
		if (!scene) return {{"ok", false}, {"message", "An original scene is missing. Recover it from the scene collection backup before restoring."}};
		QSet<qint64> originalIds;
		for (const auto &entry : saved.value("items").toArray()) {
			const auto row = entry.toObject();
			originalIds.insert(row.value("itemId").toString().toLongLong());
			auto *item = obs_scene_find_sceneitem_by_id(scene, row.value("itemId").toString().toLongLong());
			if (!item || QString::fromUtf8(obs_source_get_uuid(obs_sceneitem_get_source(item))) != row.value("sourceUuid").toString())
				return {{"ok", false}, {"message", "An original source is missing or replaced. Nothing was restored; recover the scene collection backup first."}};
			restore.push_back({OBSSceneItem(item), deserialize(row.value("transform").toObject())});
		}
		for (auto *item : motionItems(scene))
			if (!originalIds.contains(obs_sceneitem_get_id(item))) additions.emplace_back(item);
	}
	if (restore.empty()) return {{"ok", false}, {"message", "No original snapshots for this collection yet. Originals are protected before the first live motion."}};
	OBSSourceAutoRelease originalScene;
	const QJsonValue savedProgram = originalScenes.value(motionCollection());
	const QJsonObject program = savedProgram.toObject();
	const QString sceneUuid = savedProgram.isString() ? savedProgram.toString() : program.value("scene").toString();
	if (!sceneUuid.isEmpty()) {
		originalScene = obs_get_source_by_uuid(sceneUuid.toUtf8().constData());
		if (!originalScene) return {{"ok", false}, {"message", "The original on-air scene is missing. Nothing was restored; recover the collection backup first."}};
	}
	OBSSourceAutoRelease originalPortrait;
	OBSCanvasAutoRelease portraitCanvas = obs_get_canvas_by_name("Pulse Weaver Vertical");
	const QString portraitUuid = program.value("portrait").toString();
	if (!portraitUuid.isEmpty()) {
		originalPortrait = obs_get_source_by_uuid(portraitUuid.toUtf8().constData());
		if (!originalPortrait || !portraitCanvas) return {{"ok", false}, {"message", "The original portrait scene is missing. Nothing was restored."}};
	}
	const QString originalStage = program.value("stage").toString();
	const int originalStageIndex = originalStage.isEmpty() ? -1 : findStage(originalStage);
	if (!originalStage.isEmpty() && originalStageIndex < 0)
		return {{"ok", false}, {"message", "The original Stage is missing. Nothing was restored."}};
	animationTimer.stop(); stageTimer.stop();
	if (active) complete(false, "Stopped to restore original scenes.");
	setAppliedLook({});
	// Retain added source references so saved looks can be played again after restore.
	for (auto &item : additions) obs_sceneitem_set_visible(item, false);
	std::stable_sort(restore.begin(), restore.end(), [](const auto &a, const auto &b) { return a.transform.order < b.transform.order; });
	for (auto &entry : restore) apply(entry.item, entry.transform, true);
	QJsonObject stage;
	if (originalStageIndex >= 0) {
		stage = QJsonDocument::fromJson(stageSelector()->itemData(originalStageIndex).toString().toUtf8()).object();
		switchStage(originalStageIndex);
	}
	if (originalScene && stage.value("horizontal").toString() != QString::fromUtf8(obs_source_get_name(originalScene)))
		obs_frontend_set_current_scene(originalScene);
	if (originalPortrait && stage.value("vertical").toString() != QString::fromUtf8(obs_source_get_name(originalPortrait)))
		obs_canvas_set_channel(portraitCanvas, 0, originalPortrait);
	else if (program.contains("portrait") && portraitUuid.isEmpty() && portraitCanvas && stage.value("vertical").toString().isEmpty())
		obs_canvas_set_channel(portraitCanvas, 0, nullptr);
	lastRestore.clear();
	obs_frontend_save();
	emitEvent("motion_state", {{"state", "finished"}, {"name", "Original scenes"}, {"message", "Original scenes restored."}});
	return {{"ok", true}, {"message", "Original scenes restored. Protected snapshots remain available for future restores."}};
}

void PulseMotionEngine::prepareCoveragePairs(Execution &execution)
{
	execution.coveragePairs.clear();
	const bool reflow = usesReflow(execution.action);
	std::vector<bool> paired(execution.tracks.size(), false);
	for (std::size_t i = 0; i < execution.tracks.size(); ++i) {
		if (paired[i]) continue;
		Track a = execution.tracks[i];
		if (reflow && a.graphic) continue;
		obs_scene_t *scene = obs_sceneitem_get_scene(a.item);
		obs_source_t *owner = scene ? obs_scene_get_source(scene) : nullptr;
		const float width = owner ? float(obs_source_get_width(owner)) : 0.0f;
		const float height = owner ? float(obs_source_get_height(owner)) : 0.0f;
		if (width <= 0.0f || height <= 0.0f) continue;
		if (reflow) {
			obs_source_t *source = obs_sceneitem_get_source(a.item);
			a.from = coverageTransform(a.from,obs_source_get_width(source),obs_source_get_height(source));
			a.target = coverageTransform(a.target,obs_source_get_width(source),obs_source_get_height(source));
			if (!a.from.visible && a.target.visible && a.target.rotation == 0 && a.target.boundsType != OBS_BOUNDS_NONE) {
				auto clipped = [width,height](const Transform &value) {
				return QRectF(value.pos.x,value.pos.y,value.bounds.x,value.bounds.y).intersected(QRectF(0,0,width,height));
				};
				const QRectF arriving = clipped(a.target);
				if (arriving.width()*arriving.height() >= width*height*0.24f)
					for (std::size_t j = 0; j < execution.tracks.size(); ++j) {
						if (j == i || paired[j]) continue;
						const Track &other = execution.tracks[j];
						if (other.graphic || other.container != a.container || !other.from.visible) continue;
						obs_source_t *otherSource=obs_sceneitem_get_source(other.item);
						const Transform leaving=coverageTransform(other.from,obs_source_get_width(otherSource),obs_source_get_height(otherSource));
						const Transform destination=coverageTransform(other.target,obs_source_get_width(otherSource),obs_source_get_height(otherSource));
						if (leaving.rotation != 0 || leaving.boundsType == OBS_BOUNDS_NONE) continue;
						if (other.target.visible && destination.boundsType == OBS_BOUNDS_NONE) continue;
						const QRectF old = clipped(leaving);
						const float tolerance=std::max(8.0f,std::min(width,height)*0.015f);
						const bool sameRegion=std::abs(old.left()-arriving.left())<=tolerance && std::abs(old.right()-arriving.right())<=tolerance &&
							std::abs(old.top()-arriving.top())<=tolerance && std::abs(old.bottom()-arriving.bottom())<=tolerance;
						const bool shrinking=!other.target.visible || destination.bounds.x*destination.bounds.y < leaving.bounds.x*leaving.bounds.y*0.75f;
						if (!sameRegion || !shrinking) continue;
						execution.coveragePairs.push_back({Execution::CoveragePair::Kind::RevealRegion,i,j,width,height});
						paired[i]=paired[j]=true;
						break;
					}
			}
			if (paired[i]) continue;
		}
		if (!a.from.visible || !a.target.visible) continue;
		const auto full = [width, height](const Transform &t) {
			return t.boundsType != OBS_BOUNDS_NONE && t.pos.x < width * 0.08f &&
				t.pos.y < height * 0.08f && t.bounds.x >= width * 0.9f &&
				t.bounds.y >= height * 0.9f;
		};
		const auto inset = [width, height](const Transform &t) {
			return t.boundsType != OBS_BOUNDS_NONE && t.pos.x >= width * 0.45f &&
				t.pos.y < height * 0.2f && t.bounds.x <= width * 0.45f &&
				t.bounds.y <= height * 0.45f;
		};
		const auto top = [width, height](const Transform &t) {
			return t.boundsType != OBS_BOUNDS_NONE && t.pos.y < height * 0.08f &&
				t.bounds.x >= width * 0.9f && t.bounds.y >= height * 0.2f &&
				t.bounds.y < height * 0.5f;
		};
		const auto bottom = [width, height](const Transform &t) {
			return t.boundsType != OBS_BOUNDS_NONE && t.pos.y >= height * 0.2f &&
				t.bounds.x >= width * 0.9f && t.bounds.y > height * 0.5f &&
				t.pos.y + t.bounds.y >= height * 0.9f;
		};
		const auto insetColumn = [width, height, reflow](const Track &camera, const Track &content) {
			if (width <= height * 1.2f || camera.graphic || content.graphic) return false;
			const auto rectangle = [](const Transform &t) {
				return t.boundsType != OBS_BOUNDS_NONE && t.alignment == (OBS_ALIGN_TOP | OBS_ALIGN_LEFT) &&
					std::abs(t.rotation) < 0.001f;
			};
			const auto matches = [&](const Transform &inset, const Transform &full,
						const Transform &column, const Transform &panel) {
				return rectangle(inset) && rectangle(full) && rectangle(column) && rectangle(panel) &&
					(reflow || (inset.boundsType == OBS_BOUNDS_SCALE_OUTER && inset.boundsCrop &&
					 column.boundsType == OBS_BOUNDS_SCALE_OUTER && column.boundsCrop)) &&
					inset.pos.x >= 0 && inset.pos.x < width * 0.2f &&
					inset.bounds.x > 0 && inset.bounds.x <= width * 0.45f &&
					inset.bounds.y > 0 && inset.bounds.y <= height * 0.5f &&
					std::abs(full.pos.x) <= 1 && std::abs(full.pos.y) <= 1 &&
					std::abs(full.bounds.x - width) <= 1 && std::abs(full.bounds.y - height) <= 1 &&
					std::abs(column.pos.x) <= 1 && std::abs(column.pos.y) <= 1 &&
					column.bounds.x >= width * 0.2f && column.bounds.x <= width * 0.75f &&
					std::abs(column.bounds.y - height) <= 1 && std::abs(panel.pos.y) <= 1 &&
					std::abs(panel.bounds.y - height) <= 1 &&
					std::abs(panel.pos.x - column.bounds.x) <= 1 &&
					std::abs(panel.pos.x + panel.bounds.x - width) <= 1;
			};
			return matches(camera.from, content.from, camera.target, content.target) ||
				matches(camera.target, content.target, camera.from, content.from);
		};
		for (std::size_t j = i + 1; j < execution.tracks.size(); ++j) {
			if (paired[j]) continue;
			Track b = execution.tracks[j];
			if (reflow && b.graphic) continue;
			if (reflow) {
				obs_source_t *source=obs_sceneitem_get_source(b.item);
				b.from=coverageTransform(b.from,obs_source_get_width(source),obs_source_get_height(source));
				b.target=coverageTransform(b.target,obs_source_get_width(source),obs_source_get_height(source));
			}
			if (a.container != b.container || !b.from.visible || !b.target.visible) continue;
			if (width > height * 1.2f && full(a.from) && inset(a.target) &&
			    inset(b.from) && full(b.target)) {
				execution.coveragePairs.push_back({Execution::CoveragePair::Kind::FullInset, j, i, width, height});
			} else if (width > height * 1.2f && inset(a.from) && full(a.target) &&
			           full(b.from) && inset(b.target)) {
				execution.coveragePairs.push_back({Execution::CoveragePair::Kind::FullInset, i, j, width, height});
			} else if (height > width * 1.2f && top(a.from) && bottom(a.target) &&
			           bottom(b.from) && top(b.target)) {
				execution.coveragePairs.push_back({Execution::CoveragePair::Kind::PortraitSplit, i, j, width, height});
			} else if (height > width * 1.2f && bottom(a.from) && top(a.target) &&
			           top(b.from) && bottom(b.target)) {
				execution.coveragePairs.push_back({Execution::CoveragePair::Kind::PortraitSplit, j, i, width, height});
			} else if (insetColumn(a, b)) {
				execution.coveragePairs.push_back({Execution::CoveragePair::Kind::InsetColumn, i, j, width, height});
			} else if (insetColumn(b, a)) {
				execution.coveragePairs.push_back({Execution::CoveragePair::Kind::InsetColumn, j, i, width, height});
			} else {
				continue;
			}
			paired[i] = paired[j] = true;
			break;
		}
	}
}

QJsonObject PulseMotionEngine::runAction(const QString &idOrName, const QString &requestId)
{
	if (!requestId.isEmpty() && requestResults.contains(requestId))
		return requestResults.value(requestId);
	const QJsonObject action = actionByIdentity(idOrName);
	if (action.isEmpty())
		return {{"ok", false}, {"message", "Motion action was not found. Refresh the controller’s action list."}};
	if (action.value("draft").toBool())
		return {{"ok", false}, {"message", "This imported action is still a draft. Review and save it in Pulse Weaver first."}};
	if (active) {
		if (active->action.value("id") == action.value("id") && action.value("kind") == "punch") {
			active->holdUntil = std::max(active->holdUntil,
				QDateTime::currentMSecsSinceEpoch() + action.value("holdMs").toInt(5000));
			const QJsonObject result{{"ok", true}, {"accepted", true}, {"executionId", active->id},
				{"message", "Camera close-up timer restarted."}};
			if (!requestId.isEmpty()) requestResults.insert(requestId, result);
			return result;
		}
		if (action.value("kind") != "layout" || active->action.value("kind") != "layout")
			return {{"ok", false}, {"message", "Another motion action is running. Stop or restore it before starting this one."}, {"executionId", active->id}};
	}
	auto execution = std::make_unique<Execution>();
	execution->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
	execution->requestId = requestId;
	execution->action = action;
	execution->generation = ++generation;
	QString error;
	if (!prepareExecution(*execution, error) || !preserveOriginals(*execution, error))
		return {{"ok", false}, {"message", error}};
	if (active) {
		if (active->phase != "changing_stage")
			setAppliedLook({});
		complete(false, "Transition replaced by the next stage look.");
		for (Track &track : execution->tracks)
			track.baseline = track.from = capture(track.item);
	}
	active = std::move(execution);
	const QString policy = action.value("policy").toString("switch");
	const int targetStage = policy == "switch" ? findStage(action.value("stage").toString()) : -1;
	if (targetStage >= 0 && stageSelector() && targetStage != stageSelector()->currentIndex()) {
		active->phase = "changing_stage";
		active->clock.start();
		// The destination scenes are still off air. Load the requested look into
		// them now so the stinger reveals the finished composition at its cut.
		applyTracks(active->tracks, &Track::target);
		active->preloadedStage = true;
		switchStage(targetStage);
		stageTimer.start(stageReadinessDelay(action));
		setStatus("Changing to Stage “" + action.value("stage").toString() + "”…");
		emitEvent("motion_state", {{"state", "changing_stage"}, {"executionId", active->id},
			{"action", action.value("id")}, {"name", action.value("name")}});
	} else {
		if (action.value("activateScene").toBool() && action.value("stage").toString().isEmpty()) {
			OBSSourceAutoRelease source = obs_get_source_by_name(action.value("container").toString().toUtf8().constData());
			OBSSourceAutoRelease current = obs_frontend_get_current_scene();
			if (source && source.Get() != current.Get() && obs_scene_from_source(source)) obs_frontend_set_current_scene(source);
		}
		beginAfterStage();
	}
	const QJsonObject result{{"ok", true}, {"accepted", true}, {"executionId", active ? active->id : QString()},
		{"message", "Action accepted: “" + action.value("name").toString() + "”."}};
	if (!requestId.isEmpty()) requestResults.insert(requestId, result);
	return result;
}

void PulseMotionEngine::beginAfterStage()
{
	if (!active) return;
	if (active->phase == "changing_stage") {
		QWidget *window = static_cast<QWidget *>(obs_frontend_get_main_window());
		OBSSourceAutoRelease transition = obs_frontend_get_current_transition();
		OBSCanvasAutoRelease canvas = obs_get_canvas_by_name("Pulse Weaver Vertical");
		OBSSourceAutoRelease portrait = canvas ? obs_canvas_get_channel(canvas, 0) : nullptr;
		const bool transitioning = (window && window->property("pulseWeaverStageTransitionPending").toBool()) ||
			(transition && obs_transition_is_active(transition)) ||
			(portrait && obs_transition_is_active(portrait));
		if (transitioning) {
			if (active->clock.elapsed() > 30000) { complete(false, "Stage transition did not finish. Check the stinger media."); return; }
			stageTimer.start(50); return;
		}
	}
	if (active->action.value("kind") == "layout")
		active->lookScope = currentLookScope();
	if (active->preloadedStage) {
		finishMove();
		return;
	}
	active->phase = "moving";
	active->clock.restart();
	active->orderCommitted = false;
	active->graphicCommitted = false;
	for (Track &track : active->tracks) {
		track.baseline = track.from = capture(track.item);
		if (active->action.value("kind") == "punch")
			track.target = punchTarget(track.item, track.baseline,
				active->action.value("zoomPercent").toDouble(150.0) / 100.0,
				active->action.value("focusX").toDouble(0.5), active->action.value("focusY").toDouble(0.42));
		obs_scene_t *scene = obs_sceneitem_get_scene(track.item);
		const float width = scene ? float(obs_source_get_width(obs_scene_get_source(scene))) : 0.0f;
		if (active->action.value("kind") == "layout" && track.graphic &&
		    track.from.visible != track.target.visible)
			continue;
		// Place entering layers outside the canvas before revealing them.
		const float height = scene ? float(obs_source_get_height(obs_scene_get_source(scene))) : 0.0f;
		apply(track.item, usesReflow(active->action) ?
			reflowFrame(track, 0.0, width, height) : transitionFrame(track.from, track.target, 0.0, width));
		if (active->action.value("kind") == "layout" && !track.from.visible && track.target.visible)
			moveInLook(*active, track.item, track.target.order);
		obs_sceneitem_set_visible(track.item, track.from.visible || track.target.visible);
	}
	if (active->action.value("kind") == "layout") prepareCoveragePairs(*active);
	setStatus("Running “" + active->action.value("name").toString() + "”…");
	emitEvent("motion_state", {{"state", "running"}, {"executionId", active->id},
		{"action", active->action.value("id")}, {"name", active->action.value("name")}, {"stage", activeStageName()}});
	if (active->durationMs <= 0) {
		finishMove();
	} else {
		animationTimer.start();
	}
}

void PulseMotionEngine::applyMovementFrame(Execution &execution, double progress)
{
	if (progress >= 1.0) {
		applyTracks(execution.tracks, &Track::target);
		return;
	}
	std::vector<bool> covered(execution.tracks.size(), false);
	if (!execution.restoring)
		for (const Execution::CoveragePair &pair : execution.coveragePairs)
			covered[pair.incoming] = covered[pair.outgoing] = true;
	if (!execution.restoring && !execution.graphicCommitted && progress >= 0.5) {
		// Hide old artwork before revealing the new full-canvas graphics.
		for (Track &track : execution.tracks)
			if (track.graphic && track.from.visible && !track.target.visible)
				apply(track.item, track.target, true, false);
		for (Track &track : execution.tracks)
			if (track.graphic && !track.from.visible && track.target.visible)
				apply(track.item, track.target, true, false);
		execution.graphicCommitted = true;
	}
	if (!execution.restoring && !execution.orderCommitted && progress >= 0.6) {
		// Swap the stack after continuous sources have travelled most of the way.
		// Incoming sources were prepared off canvas before their first visible frame.
		for (Track &track : execution.tracks)
			if (!covered[&track - execution.tracks.data()] && track.from.visible && track.target.visible)
				moveInLook(execution, track.item, track.target.order);
		execution.orderCommitted = true;
	}
	if (usesReflow(execution.action)) {
		for (Execution::CoveragePair &pair : execution.coveragePairs) {
			if (execution.restoring) break;
			Track &incoming=execution.tracks[pair.incoming], &outgoing=execution.tracks[pair.outgoing];
			obs_source_t *enterSource=obs_sceneitem_get_source(incoming.item), *leaveSource=obs_sceneitem_get_source(outgoing.item);
			auto setOrder=[&execution](obs_sceneitem_t *item,int order) {
				if(obs_sceneitem_get_order_position(item)!=order)moveInLook(execution, item,order);
			};
			auto enterAboveLeaving=[&] {
				const int leavingOrder=obs_sceneitem_get_order_position(outgoing.item);
				const int enteringOrder=obs_sceneitem_get_order_position(incoming.item);
				setOrder(incoming.item,enteringOrder<leavingOrder ? leavingOrder : leavingOrder+1);
			};
			auto enterBlend=[&](const Transform &from,const Transform &to,double phase) {
				return blendVisual(from,to,phase,obs_source_get_width(enterSource),obs_source_get_height(enterSource));
			};
			auto leaveBlend=[&](const Transform &from,const Transform &to,double phase) {
				return blendVisual(from,to,phase,obs_source_get_width(leaveSource),obs_source_get_height(leaveSource));
			};
			Transform enterFrame,leaveFrame;
			if (pair.kind == Execution::CoveragePair::Kind::RevealRegion || pair.kind == Execution::CoveragePair::Kind::FullInset) {
				if (progress < 0.65) {
					enterFrame=pair.kind == Execution::CoveragePair::Kind::RevealRegion ?
						reflowFrame(incoming,progress/0.65,pair.width,pair.height) : enterBlend(incoming.from,incoming.target,progress/0.65);
					leaveFrame=outgoing.from;
					enterAboveLeaving();
				} else {
					enterFrame=incoming.target;
					if (outgoing.target.visible) {
						Transform tiny=visualTransform(outgoing.target,obs_source_get_width(leaveSource),obs_source_get_height(leaveSource));
						const float w=(int(obs_source_get_width(leaveSource))-tiny.crop.left-tiny.crop.right)*tiny.scale.x;
						const float h=(int(obs_source_get_height(leaveSource))-tiny.crop.top-tiny.crop.bottom)*tiny.scale.y;
						tiny.pos.x+=w*0.49f;tiny.pos.y+=h*0.49f;tiny.scale.x*=0.02f;tiny.scale.y*=0.02f;
						leaveFrame=leaveBlend(tiny,outgoing.target,(progress-0.65)/0.35);
						setOrder(incoming.item,incoming.target.order);
						setOrder(outgoing.item,outgoing.target.order);
					} else {
						leaveFrame=reflowFrame(outgoing,(progress-0.65)/0.35,pair.width,pair.height);
						enterAboveLeaving();
					}
				}
			} else if (pair.kind == Execution::CoveragePair::Kind::InsetColumn) {
				const auto fromRect=coverageTransform(incoming.from,obs_source_get_width(enterSource),obs_source_get_height(enterSource));
				const auto toRect=coverageTransform(incoming.target,obs_source_get_width(enterSource),obs_source_get_height(enterSource));
				const bool expanding=toRect.bounds.y>fromRect.bounds.y;
				const double camera=expanding ? std::min(1.0,progress/0.65) : std::max(0.0,(progress-0.35)/0.65);
				const double content=expanding ? std::max(0.0,(progress-0.65)/0.35) : std::min(1.0,progress/0.35);
				enterFrame=enterBlend(incoming.from,incoming.target,camera);leaveFrame=leaveBlend(outgoing.from,outgoing.target,content);
				setOrder(outgoing.item,std::min(incoming.from.order,outgoing.from.order));
				setOrder(incoming.item,std::max(incoming.from.order,outgoing.from.order));
			} else {
				auto full=[&pair](Transform value) {
					value.pos={0,0};value.bounds={pair.width,pair.height};value.boundsType=OBS_BOUNDS_SCALE_OUTER;
					value.boundsCrop=true;value.boundsAlignment=0;value.alignment=5;return value;
				};
				const Transform enterFull=full(incoming.from),leaveFull=full(outgoing.from);
				if (progress<0.4) {enterFrame=enterBlend(incoming.from,enterFull,progress/0.4);leaveFrame=outgoing.from;}
				else if (progress<0.7) {enterFrame=enterFull;leaveFrame=leaveBlend(outgoing.from,leaveFull,(progress-0.4)/0.3);}
				else {enterFrame=enterBlend(enterFull,incoming.target,(progress-0.7)/0.3);leaveFrame=leaveBlend(leaveFull,outgoing.target,(progress-0.7)/0.3);}
			}
			apply(incoming.item,enterFrame);apply(outgoing.item,leaveFrame);
		}
		for (Track &track : execution.tracks) {
			if (covered[&track-execution.tracks.data()]) continue;
			if (!execution.restoring && track.graphic && track.from.visible != track.target.visible)
				continue;
			obs_scene_t *scene = obs_sceneitem_get_scene(track.item);
			obs_source_t *owner = scene ? obs_scene_get_source(scene) : nullptr;
			const float width = owner ? float(obs_source_get_width(owner)) : 0;
			const float height = owner ? float(obs_source_get_height(owner)) : 0;
			apply(track.item, reflowFrame(track, progress, width, height));
		}
		return;
	}
	if (!execution.restoring) {
		for (Execution::CoveragePair &pair : execution.coveragePairs) {
			Track &incoming = execution.tracks[pair.incoming];
			Track &outgoing = execution.tracks[pair.outgoing];
			Transform enterFrame, leaveFrame;
			if (pair.kind == Execution::CoveragePair::Kind::FullInset) {
				if (progress < 0.5) {
					enterFrame = interpolate(incoming.from, incoming.target, progress * 2.0);
					enterFrame.boundsType = OBS_BOUNDS_SCALE_OUTER;
					enterFrame.boundsCrop = true;
					leaveFrame = outgoing.from;
				} else {
					enterFrame = incoming.target;
					Transform insetStart = outgoing.target;
					insetStart.pos.x += insetStart.bounds.x * 0.5f;
					insetStart.pos.y += insetStart.bounds.y * 0.5f;
					insetStart.bounds = {1.0f, 1.0f};
					leaveFrame = interpolate(insetStart, outgoing.target, (progress - 0.5) * 2.0);
					if (!pair.orderCommitted) {
						moveInLook(execution, incoming.item, incoming.target.order);
						moveInLook(execution, outgoing.item, outgoing.target.order);
						pair.orderCommitted = true;
					}
				}
			} else if (pair.kind == Execution::CoveragePair::Kind::InsetColumn) {
				// Keep content behind the expanding camera until it covers the whole
				// column. In reverse, fill the canvas before shrinking the camera.
				const bool expanding = incoming.target.bounds.y > incoming.from.bounds.y;
				const double cameraProgress = expanding ? std::min(1.0, progress / 0.65) :
					std::max(0.0, (progress - 0.35) / 0.65);
				const double contentProgress = expanding ? std::max(0.0, (progress - 0.65) / 0.35) :
					std::min(1.0, progress / 0.35);
				enterFrame = interpolate(incoming.from, incoming.target, cameraProgress);
				leaveFrame = interpolate(outgoing.from, outgoing.target, contentProgress);
				if (progress > 0.0 && progress < 1.0 && !pair.orderCommitted) {
					moveInLook(execution, outgoing.item, std::min(incoming.from.order, outgoing.from.order));
					moveInLook(execution, incoming.item, std::max(incoming.from.order, outgoing.from.order));
					pair.orderCommitted = true;
				}
			} else {
				auto fullFrame = [&pair](const Transform &value) {
					Transform full = value;
					full.pos = {0.0f, 0.0f};
					full.bounds = {pair.width, pair.height};
					full.boundsType = OBS_BOUNDS_SCALE_OUTER;
					full.boundsCrop = true;
					full.boundsAlignment = 0;
					full.alignment = 5;
					return full;
				};
				const Transform enterFull = fullFrame(incoming.from);
				const Transform leaveFull = fullFrame(outgoing.from);
				if (progress < 0.4) {
					enterFrame = interpolate(incoming.from, enterFull, progress / 0.4);
					leaveFrame = outgoing.from;
				} else if (progress < 0.7) {
					enterFrame = enterFull;
					leaveFrame = interpolate(outgoing.from, leaveFull, (progress - 0.4) / 0.3);
				} else {
					enterFrame = interpolate(enterFull, incoming.target, (progress - 0.7) / 0.3);
					leaveFrame = interpolate(leaveFull, outgoing.target, (progress - 0.7) / 0.3);
				}
				if (progress > 0.0 && progress < 1.0) {
					enterFrame.boundsType = leaveFrame.boundsType = OBS_BOUNDS_SCALE_OUTER;
					enterFrame.boundsCrop = leaveFrame.boundsCrop = true;
				}
			}
			apply(incoming.item, enterFrame, progress >= 1.0);
			apply(outgoing.item, leaveFrame, progress >= 1.0);
		}
	}
	for (Track &track : execution.tracks) {
		if (covered[&track - execution.tracks.data()]) continue;
		if (!execution.restoring && track.graphic &&
		    track.from.visible != track.target.visible)
			continue;
		obs_scene_t *scene = obs_sceneitem_get_scene(track.item);
		const float width = scene ? float(obs_source_get_width(obs_scene_get_source(scene))) : 0.0f;
		const Transform frame = execution.restoring ? interpolate(track.from, track.target, progress) : transitionFrame(track.from, track.target, progress, width);
		apply(track.item, frame, progress >= 1.0);
	}
}

void PulseMotionEngine::tick()
{
	if (!active) {
		animationTimer.stop();
		return;
	}
	if (active->phase == "holding") {
		if (QDateTime::currentMSecsSinceEpoch() >= active->holdUntil)
			beginRestore("Hold finished");
		return;
	}
	if (active->phase != "moving" && active->phase != "restoring") return;
	const double progress = active->durationMs <= 0 ? 1.0 :
		std::min(1.0, double(active->clock.elapsed()) / double(active->durationMs));
	if (progress < 1.0) {
		applyMovementFrame(*active, progress);
		return;
	}
	if (active->phase == "restoring") {
		applyTracks(active->tracks, &Track::baseline);
		complete(true, "Original source state restored.");
	} else {
		finishMove();
	}
}

void PulseMotionEngine::finishMove()
{
	if (!active) return;
	applyTracks(active->tracks, &Track::target);
	if (active->action.value("kind") == "punch" && active->action.value("restore").toBool(true)) {
		active->phase = "holding";
		active->holdUntil = std::max(active->holdUntil,
			QDateTime::currentMSecsSinceEpoch() + std::max(0, active->action.value("holdMs").toInt(5000)));
		if (!animationTimer.isActive()) animationTimer.start();
		setStatus("Close-up active. Press Stop + Restore at any time.");
		return;
	}
	lastRestore = active->tracks;
	for (Track &track : lastRestore) track.item = nullptr;
	complete(true, "Reached the saved layout.", active->action.value("kind") == "layout");
}

void PulseMotionEngine::beginRestore(const QString &reason, bool operatorRequested)
{
	if (!active) return;
	stageTimer.stop();
	active->phase = "restoring";
	active->restoring = true;
	active->clock.restart();
	active->durationMs = operatorRequested ? std::min(active->durationMs, 350) : active->durationMs;
	for (Track &track : active->tracks) {
		track.from = capture(track.item);
		track.target = track.baseline;
		if (track.baseline.visible) obs_sceneitem_set_visible(track.item, true);
	}
	std::stable_sort(active->tracks.begin(), active->tracks.end(), [](const auto &a, const auto &b) { return a.target.order < b.target.order; });
	setStatus(reason + ". Restoring…");
	if (active->durationMs <= 0) {
		applyTracks(active->tracks, &Track::baseline);
		complete(true, "Original source state restored.");
	} else if (!animationTimer.isActive()) {
		animationTimer.start();
	}
}

void PulseMotionEngine::complete(bool ok, const QString &message, bool reachedLayout)
{
	if (!active) return;
	animationTimer.stop();
	stageTimer.stop();
	if (!ok && active->preloadedStage && active->phase == "changing_stage")
		applyTracks(active->tracks, &Track::baseline);
	const QString executionId = active->id;
	const QString actionId = active->action.value("id").toString();
	const QString name = active->action.value("name").toString();
	const QString requestId = active->requestId;
	const bool returnStage = ok && active->action.value("returnStage").toBool() &&
		!active->previousStage.isEmpty() && active->previousStage != active->actionStage &&
		activeStageName() == active->actionStage;
	const QString previousStage = active->previousStage;
	const QJsonObject scope = active->lookScope;
	const bool applied = ok && reachedLayout && !returnStage && scope == currentLookScope() &&
		scope.value("stage").toString() == active->actionStage &&
		(!scope.value("horizontal").toString().isEmpty() || !scope.value("vertical").toString().isEmpty());
	active.reset();
	if (returnStage) {
		const int previous = findStage(previousStage);
		if (previous >= 0) switchStage(previous);
	}
	if (applied) {
		setAppliedLook({{"id", actionId}, {"scope", scope}});
		obs_frontend_save();
	}
	setStatus(message);
	const QJsonObject result{{"ok", ok}, {"executionId", executionId}, {"action", actionId}, {"name", name},
		{"message", message}, {"stage", activeStageName()}};
	if (!requestId.isEmpty()) requestResults.insert(requestId, result);
	while (requestResults.size() > 64) requestResults.erase(requestResults.begin());
	QJsonObject event = result;
	event.insert("state", ok ? "finished" : "failed");
	emitEvent("motion_state", event);
}

QJsonObject PulseMotionEngine::stopAction(const QString &executionId, bool restore)
{
	if (!active)
		return restore ? restoreLast() : QJsonObject{{"ok", true}, {"message", "No motion action is running."}};
	if (!executionId.isEmpty() && executionId != active->id)
		return {{"ok", false}, {"message", "That motion execution is no longer running."}};
	if (restore) {
		if (active->phase == "changing_stage") {
			const QString id = active->id;
			if (active->preloadedStage)
				applyTracks(active->tracks, &Track::baseline);
			complete(true, "Motion stopped before source movement began.");
			return {{"ok", true}, {"accepted", true}, {"executionId", id},
				{"message", "Motion stopped before source movement began."}};
		}
		beginRestore("Stopped by the operator", true);
		return {{"ok", true}, {"accepted", true}, {"executionId", active ? active->id : QString()},
			{"message", "Stopping and restoring the sources affected by this action."}};
	}
	animationTimer.stop();
	stageTimer.stop();
	const QString id = active->id;
	const bool wasLayout = active->action.value("kind") == "layout";
	active.reset();
	if (wasLayout) {
		setAppliedLook({});
		obs_frontend_save();
	}
	return {{"ok", true}, {"executionId", id}, {"message", "Motion stopped at its current position."}};
}

QJsonObject PulseMotionEngine::restoreLast()
{
	if (active) return { {"ok", false}, {"message", "Stop the current motion before restoring the last layout."} };
	if (lastRestore.empty()) return {{"ok", true}, {"message", "There is no completed layout to restore."}};
	int restored = 0;
	for (Track &track : lastRestore) {
		OBSSceneItem item = resolveItem(track.container, track.itemId, track.sourceName, false, track.sourceUuid);
		if (!item) continue;
		track.item = item;
		++restored;
	}
	applyTracks(lastRestore, &Track::baseline);
	lastRestore.clear();
	if (restored) {
		setAppliedLook({});
		obs_frontend_save();
	}
	const QString message = restored ? QString("Restored %1 source%2.").arg(restored).arg(restored == 1 ? "" : "s") :
		QString("The saved sources no longer exist, so nothing was changed.");
	setStatus(message, restored == 0);
	return {{"ok", restored > 0}, {"message", message}, {"restored", restored}};
}

void PulseMotionEngine::cancelForManualStageChange()
{
	if (!active) return;
	if (active->phase == "changing_stage") {
		const QString name = active->action.value("name").toString();
		if (active->preloadedStage)
			applyTracks(active->tracks, &Track::baseline);
		active.reset();
		stageTimer.stop();
		setStatus("“" + name + "” was cancelled because you changed Stage.");
		emitEvent("motion_state", {{"state", "cancelled"}, {"name", name},
			{"message", "Cancelled because the operator changed Stage."}});
		return;
	}
	beginRestore("Stage changed by the operator", true);
}

void PulseMotionEngine::frontendEvent(obs_frontend_event event)
{
	if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING || event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP) {
		// Timers and held scene references belong to the collection being left.
		// Restore a temporary move before the old collection is saved; cleanup
		// itself must only release references, never modify removed sources.
		animationTimer.stop();
		stageTimer.stop();
		previewTimer.stop();
		if (active && event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING)
			applyTracks(active->tracks, &Track::baseline);
		active.reset();
		lastRestore.clear();
		setAppliedLook({});
		requestResults.clear();
		expectedStageIndex = -1;
		previewScene = nullptr;
		pairedPreviews.clear();
		draftScene = nullptr;
		parkedDrafts.clear();
		draftIds.clear();
		previewIds.clear();
		undoStates.clear();
		redoStates.clear();
		draftContainer.clear();
		mainContainer.clear();
		pairedContainer.clear();
		loadedTargets = {};
		pairedSwapState = 0;
		draftDirty = false;
		syncVisualCanvas();
		return;
	}
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING || event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED) {
		QTimer::singleShot(0, this, [this] {
			refreshEditor();
			if (pendingAppliedLook)
				setAppliedLook(*std::exchange(pendingAppliedLook, std::nullopt));
		});
		return;
	}
	if (event == OBS_FRONTEND_EVENT_SCENE_CHANGED || event == OBS_FRONTEND_EVENT_CANVAS_ADDED ||
	    event == OBS_FRONTEND_EVENT_CANVAS_REMOVED)
		validateAppliedLook();
	if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED || event == OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED) {
		populateScenes();
		populateSources();
		populateItems();
		refreshSummary();
	}
}

void PulseMotionEngine::emitEvent(QString event, QJsonObject values)
{
	values.insert("event", std::move(event));
	if (eventCallback) eventCallback(std::move(values));
}

QJsonObject PulseMotionEngine::catalogueJson() const
{
	QJsonArray catalogue;
	for (const QJsonValue &value : actions) {
		const QJsonObject action = value.toObject();
		if (action.value("draft").toBool()) continue;
		catalogue.append(QJsonObject{{"id", action.value("id")}, {"name", action.value("name")},
			{"kind", action.value("kind")}, {"stage", action.value("stage")}, {"summary", action.value("summary")}});
	}
	return {{"version", 1}, {"actions", catalogue}};
}

QJsonObject PulseMotionEngine::stateJson() const
{
	QJsonObject state = catalogueJson();
	state.insert("active", bool(active));
	state.insert("activeLook", activeLookJson());
	if (active) state.insert("execution", QJsonObject{{"id", active->id}, {"action", active->action.value("id")},
		{"name", active->action.value("name")}, {"state", active->phase}, {"stage", activeStageName()}});
	return state;
}

QJsonArray PulseMotionEngine::importLumiaLayouts(const QJsonObject &document, QJsonArray &issues) const
{
	QJsonObject layouts = document.value("layouts").toObject();
	if (layouts.isEmpty() && document.value("layoutLibraryJson").isString()) {
		const QJsonDocument nested = QJsonDocument::fromJson(document.value("layoutLibraryJson").toString().toUtf8());
		layouts = nested.object().value("layouts").toObject();
	}
	QJsonArray imported;
	for (auto iterator = layouts.begin(); iterator != layouts.end() && imported.size() < 100; ++iterator) {
		const QJsonObject layout = iterator.value().toObject();
		if (layout.isEmpty()) continue;
		const QString baseName = cleanName(layout.value("name").toString(), "Imported Lumia layout " + iterator.key());
		const QString sceneName = layout.value("sceneName").toString();
		const bool triState = layout.value("triState").toBool() || layout.value("stateCount").toInt() == 3;
		for (const QString &stateName : triState ? QStringList{"A", "B", "C"} : QStringList{"A", "B"}) {
			QJsonArray items;
			for (const QJsonValue &itemValue : layout.value("items").toArray()) {
				const QJsonObject identity = itemValue.toObject();
				const QJsonObject state = identity.value("state" + stateName).toObject();
				if (state.isEmpty()) continue;
				const QString container = state.value("container").toString(identity.value("container").toString(sceneName));
				const QString source = state.value("sourceName").toString(identity.value("sourceName").toString());
				const QString id = state.value("sceneItemId").toVariant().toString().isEmpty() ?
					identity.value("sceneItemId").toVariant().toString() : state.value("sceneItemId").toVariant().toString();
				QJsonObject transform = state.value("finalTransform").toObject();
				if (transform.isEmpty()) transform = state.value("rawTransform").toObject();
				if (transform.isEmpty()) transform = state.value("transform").toObject();
				if (source.isEmpty() || transform.isEmpty()) continue;
				Transform converted = deserialize(transform);
				converted.visible = state.value("visibilityMode").toString() == "hide" ? false :
					state.value("visibilityMode").toString() == "keep" ? true : state.value("enabled").toBool(true);
				converted.order = state.value("sceneItemIndex").toInt(converted.order);
				items.append(QJsonObject{{"container", container}, {"itemId", id}, {"source", source},
					{"transform", serialize(converted)}});
			}
			if (items.isEmpty()) {
				issues.append(QJsonObject{{"name", baseName + " · State " + stateName},
					{"status", "unsupported"}, {"message", "No readable source transforms were found."}});
				continue;
			}
			const QString name = baseName + " · State " + stateName;
			imported.append(QJsonObject{{"version", 1}, {"id", QUuid::createUuid().toString(QUuid::WithoutBraces)},
				{"name", name}, {"kind", "layout"}, {"policy", "only"}, {"stage", QString()}, {"container", sceneName},
				{"durationMs", layout.value("durationMs").toInt(PulseShow::DefaultMovementDurationMs)}, {"restore", false}, {"draft", true},
				{"items", items}, {"import", QJsonObject{{"source", "lumia_multistate"}, {"slot", iterator.key()}, {"state", stateName}}},
				{"summary", "Imported Lumia layout State " + stateName + "; choose its Stage and review source matches."}});
			issues.append(QJsonObject{{"name", name}, {"status", "needs_review"},
				{"message", "Transforms were converted. Choose a Stage and verify each source before saving."}});
		}
	}
	return imported;
}

QJsonArray PulseMotionEngine::importMoveFilters(const QJsonObject &document, QJsonArray &issues) const
{
	QJsonArray imported;
	std::function<void(const QJsonValue &, QString)> walk;
	walk = [&](const QJsonValue &value, QString owner) {
		if (imported.size() >= 150) return;
		if (value.isArray()) {
			for (const QJsonValue &child : value.toArray()) walk(child, owner);
			return;
		}
		if (!value.isObject()) return;
		const QJsonObject object = value.toObject();
		if (object.value("name").isString() && (object.contains("filters") || object.value("id").toString() == "scene"))
			owner = object.value("name").toString(owner);
		const QString id = object.value("id").toString(object.value("versioned_id").toString()).toLower();
		if (id.contains("move_source")) {
			const QJsonObject settings = object.value("settings").toObject();
			const QString source = settings.value("source").toString(settings.value("source_name").toString());
			const QString filterName = cleanName(object.value("name").toString(), "Imported Move Source");
			const bool relative = settings.value("transform_relative").toBool() ||
				jsonObject(settings.value("pos")).value("x_sign").toString().trimmed() == "+" ||
				jsonObject(settings.value("scale")).value("x_sign").toString().trimmed() == "*";
			if (owner.isEmpty() || source.isEmpty()) {
				issues.append(QJsonObject{{"name", filterName}, {"status", "unsupported"},
					{"message", "The owning scene or target source could not be identified."}});
			} else if (relative) {
				issues.append(QJsonObject{{"name", filterName}, {"status", "unsupported"},
					{"message", "Relative Move Source math is preserved in the import metadata but is not executable in this preview."}});
			} else {
				Transform target = deserialize(settings);
				QJsonObject saved{{"container", owner}, {"itemId", QString()}, {"source", source}, {"transform", serialize(target)}};
				QJsonObject compatibility{{"source", "move_source"}, {"originalId", object.value("id")},
					{"originalName", object.value("name")}, {"settings", settings}};
				imported.append(QJsonObject{{"version", 1}, {"id", QUuid::createUuid().toString(QUuid::WithoutBraces)},
					{"name", filterName}, {"kind", "layout"}, {"policy", "current"}, {"container", owner},
					{"durationMs", settings.value("duration").toInt(settings.value("duration_ms").toInt(PulseShow::DefaultMovementDurationMs))},
					{"restore", false}, {"draft", true}, {"items", QJsonArray{saved}}, {"import", compatibility},
					{"summary", "Imported Move Source draft; review target, timing and triggers."}});
				issues.append(QJsonObject{{"name", filterName}, {"status", "needs_review"},
					{"message", "Absolute transform imported. Trigger chains, audio/media actions and exact easing still need review."}});
			}
		} else if (id.contains("move_") || id.contains("move-transition")) {
			issues.append(QJsonObject{{"name", cleanName(object.value("name").toString(), id)}, {"status", "unsupported"},
				{"message", "This Move feature is preserved in the original file but has no native adapter in this preview."}});
		}
		for (auto iterator = object.begin(); iterator != object.end(); ++iterator)
			if (iterator.value().isArray() || iterator.value().isObject()) walk(iterator.value(), owner);
	};
	walk(document, {});
	return imported;
}

QJsonObject PulseMotionEngine::importDocument(const QJsonObject &document, const QString &sourceLabel)
{
	QJsonArray issues;
	QJsonArray imported;
	if (document.value("version").toInt() == 1 && document.value("actions").isArray()) {
		for (const QJsonValue &value : document.value("actions").toArray()) {
			QJsonObject action = value.toObject();
			action.insert("id", QUuid::createUuid().toString(QUuid::WithoutBraces));
			action.insert("draft", true);
			action.insert("import", QJsonObject{{"source", "pulseweaver"}, {"label", sourceLabel}});
			imported.append(action);
		}
	} else {
		const QJsonArray lumia = importLumiaLayouts(document, issues);
		const QJsonArray move = importMoveFilters(document, issues);
		for (const QJsonValue &value : lumia) imported.append(value);
		for (const QJsonValue &value : move) imported.append(value);
	}
	const QJsonArray before = actions;
	for (const QJsonValue &value : imported) actions.append(value);
	if (!imported.isEmpty() && !save()) {
		actions = before;
		return {{"ok", false}, {"imported", 0}, {"issues", issues},
			{"message", "Could not save imported actions. The existing catalogue is unchanged."}};
	}
	refreshEditor();
	if (!imported.isEmpty()) {
		editingId = imported.first().toObject().value("id").toString();
		loadActionIntoEditor(imported.first().toObject());
	}
	return {{"ok", !imported.isEmpty()}, {"imported", imported.size()}, {"issues", issues},
		{"message", imported.isEmpty() ? "No supported Move or Lumia layouts were found." :
			QString("Imported %1 draft action%2. Review and save each one before running it.")
				.arg(imported.size()).arg(imported.size() == 1 ? "" : "s")}};
}

void PulseMotionEngine::importFromFile()
{
	const QString path = QFileDialog::getOpenFileName(editor, "Import Move or Lumia setup", {}, "JSON files (*.json);;All files (*.*)");
	if (path.isEmpty()) return;
	QFile file(path);
	if (!file.open(QIODevice::ReadOnly)) {
		setStatus("Could not open the selected file.", true);
		return;
	}
	if (file.size() > 16 * 1024 * 1024) {
		setStatus("The selected JSON file is larger than 16 MB. Export only the relevant scene collection or layout library.", true);
		return;
	}
	QJsonParseError error;
	const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
	if (error.error != QJsonParseError::NoError || !document.isObject()) {
		setStatus("The selected file is not a valid JSON object.", true);
		return;
	}
	const QJsonObject result = importDocument(document.object(), QFileInfo(path).fileName());
	setStatus(result.value("message").toString(), !result.value("ok").toBool());
	if (!result.value("issues").toArray().isEmpty()) {
		QStringList details;
		for (const QJsonValue &value : result.value("issues").toArray()) {
			const QJsonObject issue = value.toObject();
			details << issue.value("name").toString() + ": " + issue.value("message").toString();
		}
		QMessageBox::information(editor, "Import review", result.value("message").toString() + "\n\n" + details.join("\n"));
	}
}
