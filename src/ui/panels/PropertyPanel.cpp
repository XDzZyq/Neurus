#include "panels/PropertyPanel.hpp"

#include "Icons.hpp"
#include "ui/UIContext.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"
#include "presets/CameraProperties.hpp"
#include "presets/DebugProperties.hpp"
#include "presets/EnvironmentProperties.hpp"
#include "presets/LightProperties.hpp"
#include "presets/MeshProperties.hpp"
#include "items/Vec3Spin.hpp"

#include "scene/Camera.hpp"
#include "scene/DebugLine.hpp"
#include "scene/DebugMesh.hpp"
#include "scene/DebugPoints.hpp"
#include "scene/Environment.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "scene/Transform.hpp"
#include "scene/ObjectID.hpp"
#include "asset/data/ImageData.hpp"
#include "asset/data/MeshData.hpp"

#include <QGridLayout>

namespace neurus {

// =========================================================================
// Constructor
// =========================================================================

PropertyPanel::PropertyPanel(QWidget* parent)
	: UIPanel(PanelType::PropertyPanel, nullptr, parent)
{
	auto* mainLayout = new QVBoxLayout(this);
	mainLayout->setContentsMargins(UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN,
		UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN);

	BuildHeader();
	mainLayout->addWidget(m_headerWidget);

	BuildTransformEditor();
	mainLayout->addWidget(m_transformGroup);

	BuildTypeSubpanels();
	mainLayout->addWidget(m_cameraProps);
	mainLayout->addWidget(m_meshProps);
	mainLayout->addWidget(m_lightProps);
	mainLayout->addWidget(m_envProps);
	mainLayout->addWidget(m_debugProps);

	// Text is filled in by the Retranslate() call at the end of this ctor.
	m_emptyLabel = new QLabel();
	m_emptyLabel->setAlignment(Qt::AlignCenter);
	QFont emptyFont = m_emptyLabel->font();
	emptyFont.setPointSize(emptyFont.pointSize() + 1);
	m_emptyLabel->setFont(emptyFont);
	m_emptyLabel->setProperty("muted", true);
	mainLayout->addWidget(m_emptyLabel);

	mainLayout->addStretch();

	m_emptyLabel->setVisible(true);
	m_headerWidget->setVisible(false);
	m_transformGroup->setEnabled(false);

	// Apply the active language (transform labels were built in English).
	Retranslate();
}

// =========================================================================
// Retranslate - re-apply transform labels / empty-state text
// =========================================================================

void PropertyPanel::Restyle()
{
	m_iconLabel->setPixmap(m_headerIcon.pixmap(20, 20));
}

void PropertyPanel::Retranslate()
{
	auto& i18n = I18n::instance();

	m_emptyLabel->setText(i18n.translate("No object selected"));
	m_transformGroup->setTitle(i18n.translate("Transform"));
	m_posLabel->setText(i18n.translate("Position"));
	m_rotLabel->setText(i18n.translate("Rotation"));
	m_sclLabel->setText(i18n.translate("Scale"));
	m_resetBtn->setText(i18n.translate("Reset Transform"));
	m_resetBtn->setToolTip(
		i18n.translateCtx("Reset position, rotation, and scale to identity values.", "Tooltip"));

	// Type-specific subpanels.
	m_cameraProps->Retranslate();
	m_meshProps->Retranslate();
	m_lightProps->Retranslate();
	m_envProps->Retranslate();
	m_debugProps->Retranslate();
}

// =========================================================================
// BuildHeader — icon + name row
// =========================================================================

void PropertyPanel::BuildHeader()
{
	m_headerWidget = new QWidget();
	auto* row = new QHBoxLayout(m_headerWidget);
	row->setContentsMargins(0, 0, 0, 4);
	row->setSpacing(UiMetrics::SPACING);

	m_iconLabel = new QLabel();
	m_iconLabel->setFixedSize(20, 20);
	row->addWidget(m_iconLabel);

	m_nameLabel = new QLabel();
	QFont f = m_nameLabel->font();
	f.setBold(true);
	m_nameLabel->setFont(f);
	m_nameLabel->setWordWrap(true);
	row->addWidget(m_nameLabel, 1);
}

// =========================================================================
// Refresh — read active object from scene selections, update UI
// =========================================================================

void PropertyPanel::Refresh(const UIContext& ctx)
{
	const Scene* scene = ctx.scene;
	if (!scene)
	{
		SetEnabled(false);
		ShowTypeSubpanel(static_cast<int>(ObjectID::GOType::NONE_GO));
		m_activeObjectId = 0;
		return;
	}

	const ObjectID* activeObj = scene->selections.GetActiveObject();
	if (!activeObj)
	{
		SetEnabled(false);
		ShowTypeSubpanel(static_cast<int>(ObjectID::GOType::NONE_GO));
		m_activeObjectId = 0;
		return;
	}

	int objectId = activeObj->GetObjectID();

	// --- Header: icon + name (lazy: only when the active UID changed) ---
	if (m_activeObjectId != objectId){
		m_headerIcon = Icons::ObjectIcon(static_cast<int>(activeObj->o_type));
		m_iconLabel->setPixmap(m_headerIcon.pixmap(20, 20));
		m_nameLabel->setText(QString::fromStdString(activeObj->o_name));
		m_activeObjectId = objectId;
	}

	// --- Transform ---
	auto* obj = const_cast<ObjectID*>(activeObj);
	void* transformPtr = obj->GetTransform();
	if (transformPtr)
	{
		auto* xform = static_cast<Transform3D*>(transformPtr);
		const glm::vec3& pos = xform->GetPosition();
		const glm::vec3& rot = xform->GetRotation();
		const glm::vec3& scl = xform->GetScale();

		// Vec3Spin::setValue dirty-checks internally.
		m_posSpin->setValue(pos.x, pos.y, pos.z);
		m_rotSpin->setValue(rot.x, rot.y, rot.z);
		m_sclSpin->setValue(scl.x, scl.y, scl.z);

		SetEnabled(true);
	}
	else
	{
		SetEnabled(false);
	}

	// --- Type-specific subpanel ---
	ShowTypeSubpanel(static_cast<int>(activeObj->o_type));
	if (activeObj->o_type == ObjectID::GOType::GO_DL ||
	    activeObj->o_type == ObjectID::GOType::GO_DP ||
	    activeObj->o_type == ObjectID::GOType::GO_DM)
	{
		// setObjectId() first: it invalidates the dirty-check caches, so the
		// setters below always write through on a selection change.
		m_debugProps->setObjectId(objectId);
		m_debugProps->setDebugType(static_cast<int>(activeObj->o_type));
	}
	switch (activeObj->o_type)
	{
	case ObjectID::GOType::GO_CAM:
	{
		auto it = scene->cam_list.find(objectId);
		if (it != scene->cam_list.end())
		{
			auto* cam = it->second.get();
			m_cameraProps->setObjectId(objectId);
			m_cameraProps->setTarget(cam->cam_tar);
			m_cameraProps->setFov(cam->cam_pers);
			// Activation is Scene state, not a Camera property: it names which
			// camera the viewport looks through and is compared by UID, so a
			// selected-but-inactive camera shows an unticked box.
			m_cameraProps->setActive(scene->ActiveCameraID() == objectId);
		}
		break;
	}
	case ObjectID::GOType::GO_MESH:
	{
		auto it = scene->mesh_list.find(objectId);
		if (it != scene->mesh_list.end())
		{
			auto* mesh = it->second.get();
			m_meshProps->setObjectId(objectId);
			// Path comes from the pooled MeshData.
			m_meshProps->setMeshPath(mesh->o_mesh ? mesh->o_mesh->GetPath() : "");
			m_meshProps->setShadowEnabled(mesh->using_shadow);
			m_meshProps->setMaterialEnabled(mesh->using_material);
		}
		break;
	}
	case ObjectID::GOType::GO_LIGHT:
	case ObjectID::GOType::GO_POLYLIGHT:
	{
		auto it = scene->light_list.find(objectId);
		if (it != scene->light_list.end())
		{
			auto* light = it->second.get();
			m_lightProps->setObjectId(objectId);
			m_lightProps->setLightType(Light::ParseLightName(light->light_type).second);
			m_lightProps->setPower(light->light_power);
			m_lightProps->setRadius(light->light_radius);
			m_lightProps->setShadowEnabled(light->use_shadow);
			m_lightProps->setCutoff(light->spot_cutoff);
			m_lightProps->setOuterCutoff(light->spot_outer_cutoff);
			m_lightProps->setSpotConeVisible(light->light_type == LightType::SPOTLIGHT);
			m_lightProps->setAreaVisible(light->light_type == LightType::AREALIGHT);
			m_lightProps->setRatio(light->area_ratio);
		}
		break;
	}
	case ObjectID::GOType::GO_ENVIR:
	{
		auto it = scene->env_list.find(objectId);
		if (it != scene->env_list.end())
		{
			auto* env = it->second.get();
			m_envProps->setObjectId(objectId);
			m_envProps->setIntensity(env->GetIntensity());
			m_envProps->setRotation(env->GetRotation());
			// Path comes from the pooled ImageData.
			auto eqData = env->GetEquirectData();
			m_envProps->setEquirectPath(eqData ? eqData->GetPath() : "");
		}
		break;
	}
	case ObjectID::GOType::GO_DL:
	{
		auto it = scene->dLine_list.find(objectId);
		if (it != scene->dLine_list.end() && it->second)
		{
			auto* line = it->second.get();
			m_debugProps->setColor(line->GetColor());
			m_debugProps->setOpacity(line->GetOpacity());
			m_debugProps->setXRay(line->GetXRay());
			m_debugProps->setLineWidth(line->GetWidth());
			m_debugProps->setStipple(line->GetStipple());
			m_debugProps->setPositions(line->GetVertices());
		}
		break;
	}
	case ObjectID::GOType::GO_DP:
	{
		auto it = scene->dPoints_list.find(objectId);
		if (it != scene->dPoints_list.end() && it->second)
		{
			auto* points = it->second.get();
			m_debugProps->setColor(points->GetColor());
			m_debugProps->setOpacity(points->GetOpacity());
			m_debugProps->setXRay(points->GetXRay());
			m_debugProps->setPointType(static_cast<int>(points->GetPointType()));
			m_debugProps->setPointScale(points->GetScale());
			m_debugProps->setProjectionMode(points->GetProjectionMode());
			m_debugProps->setPositions(points->GetPoints());
		}
		break;
	}
	case ObjectID::GOType::GO_DM:
	{
		auto it = scene->dMesh_list.find(objectId);
		if (it != scene->dMesh_list.end() && it->second)
		{
			auto* dmesh = it->second.get();
			m_debugProps->setColor(dmesh->GetColor());
			m_debugProps->setOpacity(dmesh->GetOpacity());
			m_debugProps->setXRay(dmesh->GetXRay());
			// Path comes from the pooled MeshData.
			m_debugProps->setMeshPath(
				dmesh->o_mesh ? QString::fromStdString(dmesh->o_mesh->GetPath()) : QString());
		}
		break;
	}
	default:
		break;
	}
}

// =========================================================================
// BuildTransformEditor — QGroupBox with Vec3Spin rows + Reset button
// =========================================================================

void PropertyPanel::BuildTransformEditor()
{
	m_transformGroup = new QGroupBox("Transform");
	m_transformGroup->setCheckable(false);

	auto* grid = new QGridLayout(m_transformGroup);
	grid->setContentsMargins(10, 16, 10, 10);
	grid->setHorizontalSpacing(6);
	grid->setVerticalSpacing(6);

	auto makeAxisLabel = [](const QString& text) {
		auto* lbl = new QLabel(text);
		lbl->setAlignment(Qt::AlignCenter);
		lbl->setProperty("axis", text.toLower());
		return lbl;
	};

	// Row 0: axis column headers (X=red, Y=green, Z=blue)
	grid->addWidget(new QLabel(""), 0, 0);
	grid->addWidget(makeAxisLabel("X"), 0, 1);
	grid->addWidget(makeAxisLabel("Y"), 0, 2);
	grid->addWidget(makeAxisLabel("Z"), 0, 3);

	m_posLabel = new QLabel("Position");
	grid->addWidget(m_posLabel, 1, 0);
	m_posSpin = new Vec3Spin(-100000.0, 100000.0, 0.01, 2, QString());
	grid->addWidget(m_posSpin, 1, 1, 1, 3);

	m_rotLabel = new QLabel("Rotation");
	grid->addWidget(m_rotLabel, 2, 0);
	m_rotSpin = new Vec3Spin(-360.0, 360.0, 1.0, 1, "\u00B0");
	grid->addWidget(m_rotSpin, 2, 1, 1, 3);

	m_sclLabel = new QLabel("Scale");
	grid->addWidget(m_sclLabel, 3, 0);
	m_sclSpin = new Vec3Spin(0.001, 1000.0, 0.1, 3, QString());
	m_sclSpin->setValue(1.0, 1.0, 1.0);  // initial identity
	grid->addWidget(m_sclSpin, 3, 1, 1, 3);

	m_resetBtn = new QPushButton("Reset Transform");
	m_resetBtn->setToolTip("Reset position, rotation, and scale to identity values.");
	grid->addWidget(m_resetBtn, 4, 0, 1, 4, Qt::AlignCenter);

	// --- Signal wiring ---
	// Each Vec3Spin emits valueChanged(x, y, z); one signal per transform component.
	QObject::connect(m_posSpin, &Vec3Spin::valueChanged, this,
		[this](float x, float y, float z) {
			if (m_activeObjectId == 0) return;
			emit positionChanged(editor::intent::SetPosition{m_activeObjectId, x, y, z});
		});

	QObject::connect(m_rotSpin, &Vec3Spin::valueChanged, this,
		[this](float x, float y, float z) {
			if (m_activeObjectId == 0) return;
			emit rotationChanged(editor::intent::SetRotation{m_activeObjectId, x, y, z});
		});

	QObject::connect(m_sclSpin, &Vec3Spin::valueChanged, this,
		[this](float x, float y, float z) {
			if (m_activeObjectId == 0) return;
			emit scaleChanged(editor::intent::SetScale{m_activeObjectId, x, y, z});
		});

	// --- Reset button ---
	QObject::connect(m_resetBtn, &QPushButton::clicked, this, [this]() {
		m_posSpin->setValue(0.0, 0.0, 0.0);
		m_rotSpin->setValue(0.0, 0.0, 0.0);
		m_sclSpin->setValue(1.0, 1.0, 1.0);

		if (m_activeObjectId != 0)
		{
			emit positionChanged(editor::intent::SetPosition{m_activeObjectId, 0.0f, 0.0f, 0.0f});
			emit rotationChanged(editor::intent::SetRotation{m_activeObjectId, 0.0f, 0.0f, 0.0f});
			emit scaleChanged(editor::intent::SetScale{m_activeObjectId, 1.0f, 1.0f, 1.0f});
		}
	});
}

// =========================================================================
// SetEnabled
// =========================================================================

void PropertyPanel::SetEnabled(bool enabled)
{
	m_headerWidget->setVisible(enabled);
	m_transformGroup->setVisible(enabled);
	m_transformGroup->setEnabled(enabled);
	m_emptyLabel->setVisible(!enabled);

	// Deliberately does NOT touch the type subpanels: ShowTypeSubpanel() owns
	// which one is visible and Refresh() always calls it right after. Hiding
	// them here would strip focus from the control living in the visible panel.
}

// =========================================================================
// BuildTypeSubpanels — create type-specific editors (each owns its QGroupBox)
// =========================================================================

void PropertyPanel::BuildTypeSubpanels()
{
	m_cameraProps = new CameraProperties(this);
	m_meshProps   = new MeshProperties(this);
	m_lightProps  = new LightProperties(this);
	m_envProps    = new EnvironmentProperties(this);
	m_debugProps  = new DebugProperties(this);

	// --- Forward signals from subpanels to PropertyPanel signals ---

	// Camera
	QObject::connect(m_cameraProps, &CameraProperties::targetChanged, this,
		[this](int /*objectId*/, float x, float y, float z) {
			emit cameraTargetChanged(editor::intent::SetCameraTarget{m_activeObjectId, x, y, z});
		});
	QObject::connect(m_cameraProps, &CameraProperties::fovChanged, this,
		[this](int /*objectId*/, float fov) {
			emit cameraFovChanged(editor::intent::SetCameraFov{m_activeObjectId, fov});
		});
	// Unticking sends uid 0 — the event's "deactivate" value — rather than the
	// camera's own id, so the controller needs no separate off path.
	QObject::connect(m_cameraProps, &CameraProperties::activeCameraChanged, this,
		[this](int /*objectId*/, bool active) {
			emit activeCameraChanged(editor::intent::SetActiveCamera{active ? m_activeObjectId : 0});
		});

	// Mesh
	QObject::connect(m_meshProps, &MeshProperties::shadowChanged, this,
		[this](int /*objectId*/, bool enabled) {
			emit meshShadowChanged(editor::intent::SetMeshShadow{m_activeObjectId, enabled});
		});
	QObject::connect(m_meshProps, &MeshProperties::materialChanged, this,
		[this](int /*objectId*/, bool enabled) {
			emit meshMaterialChanged(editor::intent::SetMeshMaterial{m_activeObjectId, enabled});
		});

	// Light
	QObject::connect(m_lightProps, &LightProperties::powerChanged, this,
		[this](int /*objectId*/, float power) {
			emit lightPowerChanged(editor::intent::SetLightPower{m_activeObjectId, power});
		});
	QObject::connect(m_lightProps, &LightProperties::radiusChanged, this,
		[this](int /*objectId*/, float radius) {
			emit lightRadiusChanged(editor::intent::SetLightRadius{m_activeObjectId, radius});
		});
	QObject::connect(m_lightProps, &LightProperties::shadowChanged, this,
		[this](int /*objectId*/, bool enabled) {
			emit lightShadowChanged(editor::intent::SetLightShadow{m_activeObjectId, enabled});
		});
	QObject::connect(m_lightProps, &LightProperties::cutoffChanged, this,
		[this](int /*objectId*/, float cosine) {
			emit lightCutoffChanged(editor::intent::SetLightCutoff{m_activeObjectId, cosine});
		});
	QObject::connect(m_lightProps, &LightProperties::outerCutoffChanged, this,
		[this](int /*objectId*/, float cosine) {
			emit lightOuterCutoffChanged(editor::intent::SetLightOuterCutoff{m_activeObjectId, cosine});
		});

	QObject::connect(m_lightProps, &LightProperties::ratioChanged, this,
		[this](int objectId, float ratio) {
			emit lightRatioChanged(editor::intent::SetLightRatio{objectId, ratio});
		});

	// Environment
	QObject::connect(m_envProps, &EnvironmentProperties::intensityChanged, this,
		[this](int /*objectId*/, float intensity) {
			emit envIntensityChanged(editor::intent::SetEnvironmentIntensity{m_activeObjectId, intensity});
		});
	QObject::connect(m_envProps, &EnvironmentProperties::rotationChanged, this,
		[this](int /*objectId*/, float rotation) {
			emit envRotationChanged(editor::intent::SetEnvironmentRotation{m_activeObjectId, rotation});
		});

	// Debug (one preset serves DebugLine / DebugPoints / DebugMesh)
	QObject::connect(m_debugProps, &DebugProperties::colorChanged, this,
		[this](int /*objectId*/, const glm::vec4& c) {
			emit debugColorChanged(editor::intent::SetDebugColor{m_activeObjectId, c.r, c.g, c.b, c.a});
		});
	QObject::connect(m_debugProps, &DebugProperties::opacityChanged, this,
		[this](int /*objectId*/, float opacity) {
			emit debugOpacityChanged(editor::intent::SetDebugOpacity{m_activeObjectId, opacity});
		});
	QObject::connect(m_debugProps, &DebugProperties::xrayChanged, this,
		[this](int /*objectId*/, bool xray) {
			emit debugXRayChanged(editor::intent::SetDebugXRay{m_activeObjectId, xray});
		});
	QObject::connect(m_debugProps, &DebugProperties::lineWidthChanged, this,
		[this](int /*objectId*/, float width) {
			emit debugLineWidthChanged(editor::intent::SetDebugLineWidth{m_activeObjectId, width});
		});
	QObject::connect(m_debugProps, &DebugProperties::stippleChanged, this,
		[this](int /*objectId*/, bool stipple) {
			emit debugStippleChanged(editor::intent::SetDebugLineStipple{m_activeObjectId, stipple});
		});
	QObject::connect(m_debugProps, &DebugProperties::pointTypeChanged, this,
		[this](int /*objectId*/, int pointType) {
			emit debugPointTypeChanged(editor::intent::SetDebugPointType{m_activeObjectId, pointType});
		});
	QObject::connect(m_debugProps, &DebugProperties::pointScaleChanged, this,
		[this](int /*objectId*/, float scale) {
			emit debugPointScaleChanged(editor::intent::SetDebugPointScale{m_activeObjectId, scale});
		});
	QObject::connect(m_debugProps, &DebugProperties::projectionModeChanged, this,
		[this](int /*objectId*/, int mode) {
			emit debugProjectionModeChanged(editor::intent::SetDebugProjectionMode{m_activeObjectId, mode});
		});
	// The event carries plain xyz triples, so the glm list is flattened here.
	QObject::connect(m_debugProps, &DebugProperties::positionsChanged, this,
		[this](int /*objectId*/, const std::vector<glm::vec3>& positions) {
			std::vector<float> xyz;
			xyz.reserve(positions.size() * 3);
			for (const glm::vec3& p : positions)
			{
				xyz.push_back(p.x);
				xyz.push_back(p.y);
				xyz.push_back(p.z);
			}
			emit debugPositionsChanged(editor::intent::SetDebugPositions{m_activeObjectId, std::move(xyz)});
		});

	ShowTypeSubpanel(static_cast<int>(ObjectID::GOType::NONE_GO));
}

// =========================================================================
// ShowTypeSubpanel — show only the subpanel matching the given GOType
// =========================================================================

void PropertyPanel::ShowTypeSubpanel(int goType)
{
	m_cameraProps->setVisible(goType == static_cast<int>(ObjectID::GOType::GO_CAM));
	m_meshProps->setVisible(goType == static_cast<int>(ObjectID::GOType::GO_MESH));
	m_lightProps->setVisible(goType == static_cast<int>(ObjectID::GOType::GO_LIGHT) ||
	                         goType == static_cast<int>(ObjectID::GOType::GO_POLYLIGHT));
	m_envProps->setVisible(goType == static_cast<int>(ObjectID::GOType::GO_ENVIR));
	m_debugProps->setVisible(goType == static_cast<int>(ObjectID::GOType::GO_DL) ||
	                         goType == static_cast<int>(ObjectID::GOType::GO_DP) ||
	                         goType == static_cast<int>(ObjectID::GOType::GO_DM));
}

} // namespace neurus
