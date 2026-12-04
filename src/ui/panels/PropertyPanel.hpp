#pragma once

#include "UIPanel.hpp"
#include "editor/events/SceneEvents.hpp"
#include <QGroupBox>
#include <QIcon>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>

namespace neurus {

class Vec3Spin;
class CameraProperties;
class MeshProperties;
class LightProperties;
class EnvironmentProperties;
class DebugProperties;

/**
 * @brief Property Panel displaying type/name header, editable transform, and
 *        type-specific property subpanels for the active scene object.
 *
 * Refresh() reads the active object's integer UID, updates the header, the
 * transform spins and the subpanel matching its GOType. Editing any field
 * emits a granular signal; the panel never mutates the scene itself.
 */
class PropertyPanel : public UIPanel
{
	Q_OBJECT

public:
	static constexpr PanelType kType = PanelType::PropertyPanel;

	explicit PropertyPanel(QWidget* parent = nullptr);
	~PropertyPanel() override = default;

	PropertyPanel(const PropertyPanel&) = delete;
	PropertyPanel& operator=(const PropertyPanel&) = delete;

	/** @brief Reads active object from UIContext, updates header + transform + type subpanel. */
	void Refresh(const UIContext& ctx) override;

	/** @brief Re-applies transform labels / empty-state text in the active language. */
	void Retranslate() override;
	void Restyle() override;

signals:
	// --- Transform ---
	void positionChanged(const editor::intent::SetPosition& e);
	void rotationChanged(const editor::intent::SetRotation& e);
	void scaleChanged(const editor::intent::SetScale& e);

	// --- Camera ---
	void cameraTargetChanged(const editor::intent::SetCameraTarget& e);
	void cameraFovChanged(const editor::intent::SetCameraFov& e);

	/// Camera *activation* (which camera the viewport uses); 0 = the viewport camera.
	void activeCameraChanged(const editor::intent::SetActiveCamera& e);

	// --- Mesh ---
	void meshShadowChanged(const editor::intent::SetMeshShadow& e);
	void meshMaterialChanged(const editor::intent::SetMeshMaterial& e);

	// --- Light ---
	void lightPowerChanged(const editor::intent::SetLightPower& e);
	void lightRadiusChanged(const editor::intent::SetLightRadius& e);
	void lightShadowChanged(const editor::intent::SetLightShadow& e);
	void lightCutoffChanged(const editor::intent::SetLightCutoff& e);
	void lightRatioChanged(const editor::intent::SetLightRatio& e);
	void lightOuterCutoffChanged(const editor::intent::SetLightOuterCutoff& e);

	// --- Environment ---
	void envIntensityChanged(const editor::intent::SetEnvironmentIntensity& e);
	void envRotationChanged(const editor::intent::SetEnvironmentRotation& e);

	// --- Debug objects (DebugLine / DebugPoints / DebugMesh) ---
	void debugColorChanged(const editor::intent::SetDebugColor& e);
	void debugOpacityChanged(const editor::intent::SetDebugOpacity& e);
	void debugXRayChanged(const editor::intent::SetDebugXRay& e);
	void debugLineWidthChanged(const editor::intent::SetDebugLineWidth& e);
	void debugStippleChanged(const editor::intent::SetDebugLineStipple& e);
	void debugPointTypeChanged(const editor::intent::SetDebugPointType& e);
	void debugPointScaleChanged(const editor::intent::SetDebugPointScale& e);
	void debugProjectionModeChanged(const editor::intent::SetDebugProjectionMode& e);
	void debugPositionsChanged(const editor::intent::SetDebugPositions& e);

private:
	void BuildHeader();
	void BuildTransformEditor();
	void BuildTypeSubpanels();

	/** @brief Shows only the subpanel matching the given GOType, hides all others. */
	void ShowTypeSubpanel(int goType);

	/** @brief Enables or disables header + transform group. */
	void SetEnabled(bool enabled);

	// --- State ---
	int m_activeObjectId = 0;  ///< Active object UID (0 = none); compared for lazy updates.
	QIcon m_headerIcon;

	// --- Header ---
	QWidget* m_headerWidget = nullptr;
	QLabel*  m_iconLabel    = nullptr;
	QLabel*  m_nameLabel    = nullptr;
	QLabel*  m_emptyLabel   = nullptr;

	// --- Transform editor ---
	QGroupBox*  m_transformGroup = nullptr;
	QLabel*     m_posLabel       = nullptr;
	QLabel*     m_rotLabel       = nullptr;
	QLabel*     m_sclLabel       = nullptr;
	QPushButton* m_resetBtn      = nullptr;
	Vec3Spin*   m_posSpin        = nullptr;
	Vec3Spin*   m_rotSpin        = nullptr;
	Vec3Spin*   m_sclSpin        = nullptr;

	// --- Type-specific subpanels (each owns its own QGroupBox) ---
	CameraProperties*      m_cameraProps = nullptr;
	MeshProperties*        m_meshProps   = nullptr;
	LightProperties*       m_lightProps  = nullptr;
	EnvironmentProperties* m_envProps    = nullptr;
	DebugProperties*       m_debugProps  = nullptr;  ///< Serves GO_DL, GO_DP and GO_DM.
};

} // namespace neurus
