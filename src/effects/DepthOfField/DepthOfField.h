#pragma once

class DepthOfFieldEffect : public EffectRecord
{
public:
	DepthOfFieldEffect() : EffectRecord("DepthOfField") {};

	struct ValuesStruct {
		float DistantBlur, DistantBlurStrength = 1.0f, DistantBlurStartRange, DistantBlurEndRange, BaseBlurRadius;
		float focusDistance, Radius, DiameterRange, NearBlurCutOff;
		int Mode;
		bool Enabled;
	};

	struct DepthOfFieldSettingsStruct {
		ValuesStruct	FirstPerson, ThirdPerson, VanityView;
	};
	DepthOfFieldSettingsStruct Settings;
	bool	JitterFix = true;	// UNOFFICIAL 2026-11-01 [Shaders.DepthOfField.Status] JitterFix

	// UNOFFICIAL 2026-12-03: AAA Physically Based Depth of Field (Vulkan Compute + GPU-Driven Indirect
	// Hybrid Gather/Scatter, temporal reprojection stability, full physical optics, Pip-Boy & Weapon/ADS DOF).
	struct ModernStruct {
		bool	Enabled = true;
		int		Quality = 1;				// Preset: 0 = Performance, 1 = High, 2 = Cinematic
		bool	DynamicScaling = true;		// Dynamic quality scaling under GPU/frame-time pressure
		float	DynamicTargetFps = 60.0f;	// Target FPS floor for dynamic quality scaling (30..144)

		// Physical camera model
		float	FocalLength = 50.0f;		// mm (18..200)
		float	Aperture = 2.8f;			// f-stop (1.0..16.0)
		float	SensorSize = 36.0f;			// sensor width in mm (8..70; 36 = Full Frame)
		float	CropFactor = 1.0f;			// crop factor (0.5..3.0; 1.0 = Full Frame, 1.5 = APS-C)
		float	LensBreathing = 0.15f;		// internal-focusing focal shift at close focus (0..1)
		float	MaxBlur = 16.0f;			// max bokeh radius in full-res px at 1080p (4..40)
		float	FocusSpeed = 0.35f;			// diopter autofocus transition time in seconds (0.02..2.0)
		float	FocusDeadband = 0.015f;		// diopter hysteresis deadband preventing focus hunting (0..0.15)
		float	ManualFocus = 0.0f;			// 0 = autofocus; > 0 locks focus at this distance in metres
		float	NearBlur = 0.65f;			// foreground blur multiplier (0..2)
		float	FarBlur = 1.0f;				// background blur multiplier (0..2)

		// Aperture diaphragm & optical aberrations
		int		BokehBlades = 6;			// 0 = circular, 5..9 = custom polygonal aperture blades
		float	BladeCurvature = 0.25f;		// 0 = crisp straight polygon .. 1 = rounded circular blades
		float	ApertureRotation = 0.0f;	// aperture diaphragm & diffraction rotation in degrees (-180..180)
		float	AnamorphicSqueeze = 1.0f;	// anamorphic oval squeeze (1.0 = spherical, 1.33..2.0 = anamorphic)
		float	CatEye = 0.35f;				// optical cat's-eye radial compression toward corners (0..1)
		float	PupilClipping = 0.35f;		// two-circle mechanical barrel pupil clipping (0..1)
		float	OpticalVignetting = 0.15f;	// physical aperture-coupled cos^4 vignetting (0..1)
		float	SphericalAberration = 0.20f;// -1 = creamy soft core, 0 = flat, +1 = bright crisp rim
		float	ChromaticAberration = 0.25f;// longitudinal (axial) chromatic aberration LoCA (0..1)
		float	OnionRing = 0.20f;			// concentric aspheric lens onion-ring modulation (0..1)
		float	BokehDistortion = 0.0f;		// radial pincushion/barrel edge bokeh distortion (-0.5..0.5)

		// HDR highlights, GPU-driven scatter, diffraction & temporal stability
		float	BokehHighlight = 0.85f;		// reversible HDR highlight energy boost (0..2)
		bool	ScatterEnabled = true;		// hybrid GPU-driven indirect HDR highlight scatter (off on Performance)
		float	ScatterThreshold = 0.95f;	// HDR linear luma threshold for highlight extraction (0.4..4.0)
		float	ScatterIntensity = 1.0f;	// scattered bokeh energy multiplier (1.0 = exact energy conservation)
		int		ScatterMaxSprites = 8192;	// max HDR sprites scattered per frame (256..16384)
		float	Diffraction = 0.20f;		// Fraunhofer aperture-blade diffraction starburst spikes (0..1)
		float	TemporalStability = 0.82f;	// temporal reprojection & accumulation weight (0..0.95)

		// Gameplay optics: Weapon/ADS, Pip-Boy, Dialogue & Diagnostics
		float	WeaponBlur = 0.0f;			// hip-fire weapon near-field blur (0 = sharp gun, 0..1)
		float	AdsWeaponBlur = 0.55f;		// ADS rear receiver / peripheral gun near-field blur (0..1)
		float	AdsClearRadius = 0.14f;		// screen-height radius around center keeping sights/reticle crisp in ADS
		float	AdsApertureScale = 0.75f;	// aperture f-stop multiplier while aiming (<1 = shallower cinematic ADS)
		float	PipBoyBlur = 1.0f;			// world background bokeh strength while Pip-Boy is open (Pip-Boy stays sharp)
		float	PipBoyFocus = 0.55f;		// arm's-length focus distance in metres while Pip-Boy is open (0.25..2.0)
		float	DialogueAperture = 2.0f;	// aperture f-stop during NPC dialogue (1.0..16.0)
		int		DebugView = 0;				// 0 = off, 1..12 = full diagnostic visualization suite
	};
	ModernStruct	Modern;

	struct DepthOfFieldStruct {
		bool			Enabled;
		D3DXVECTOR4		Blur, Data;
		D3DXVECTOR4		Jitter;		// UNOFFICIAL 2026-11-01 JitterFix: xy the depth's jitter after the resolve (TAAEffect::PostResolveDepthJitterUV)
	};
	DepthOfFieldStruct	Constants;

	void	UpdateConstants(), RegisterConstants(), UpdateSettings();
	bool	ShouldRender();
	bool	PipBoyDofActive() const;
	void	OnDeviceLost();
	// UNOFFICIAL 2026-10-25 (NVR DXVK): technique DistantBlurOnly as src\hlsl\NewVegas\Compute\DepthOfField.frag (EffectRecord::ExtRender)
	// UNOFFICIAL 2026-10-25 (NVR DXVK): technique AutofocusBokeh (0) as four pipelines and six passes through the frame chain (DepthOfFieldFocus,
	// Mosaic, Bokeh, Combine .frag): see ExtRender
	bool	ExtRender(IDirect3DDevice9* Device, IDirect3DSurface9* RenderTarget, IDirect3DSurface9* RenderedSurface, UINT techniqueIndex, bool ClearRenderTarget, IDirect3DSurface9* SourceBuffer) override;
	ExtPass	extPass;
	ExtPass	extFocus, extMosaic, extBokeh, extCombine;

	// UNOFFICIAL 2026-10-26 (NVR DXVK, fork-only): [Shaders.DepthOfField.Bokeh].
	struct BokehStruct {
		bool	Bokeh;
		int		BokehShape;			// 0 disc, 5..8 sides
		float	BokehThreshold;		// luma of the displayed colour above which a highlight scatters
		float	BokehIntensity;
		float	BokehSize;			// sprite radius at full blur, pixels at 1080p (scaled with the screen height)
		float	BokehRotation;		// polygon rotation, degrees
		int		BokehMaxSprites;
	};
	BokehStruct	Bokeh = {};
	void	Render(IDirect3DDevice9* Device, IDirect3DSurface9* RenderTarget, IDirect3DSurface9* RenderedSurface, UINT techniqueIndex, bool ClearRenderTarget, IDirect3DSurface9* SourceBuffer) override;
private:
	bool	ModernWanted() const;
	bool	ModernReady();
	bool	RenderModernPbr(IDirect3DDevice9* Device, IDirect3DSurface9* RenderTarget, IDirect3DSurface9* RenderedSurface);
	void	ModernRelease();

	// Vulkan pipelines (compute + GPU-driven indirect scatter geometry + full-res composite graphics)
	ID3D9NvrExtPipeline*		pbrFocusPipe = nullptr;
	ID3D9NvrExtPipeline*		pbrPrefilterPipe = nullptr;
	ID3D9NvrExtPipeline*		pbrTilePipe = nullptr;
	ID3D9NvrExtPipeline*		pbrScatterPipe = nullptr;
	ID3D9NvrExtPipeline*		pbrGatherPipe = nullptr;
	ID3D9NvrExtPipeline*		pbrTemporalPipe = nullptr;
	ID3D9NvrExtPipeline*		pbrCombinePipe = nullptr;
	ID3D9NvrExtGeometry*		pbrGeomExt = nullptr;
	ID3D9NvrExtGeometryScene*	pbrSceneExt = nullptr;

	// Vulkan buffers (std140 UBO, FocusState SSBO, IndirectArgs SSBO/Indirect, BokehSprites SSBO)
	ID3D9NvrExtBuffer*			pbrUbo = nullptr;
	ID3D9NvrExtBuffer*			pbrFocusBuf = nullptr;
	ID3D9NvrExtBuffer*			pbrIndirectBuf = nullptr;
	ID3D9NvrExtBuffer*			pbrSpriteBuf = nullptr;

	// Half-res & tile FP16 intermediate & temporal ping-pong targets
	IDirect3DTexture9*			pbrPrefilterTex = nullptr;
	IDirect3DSurface9*			pbrPrefilterSurf = nullptr;
	IDirect3DTexture9*			pbrCoCDepthTex = nullptr;
	IDirect3DSurface9*			pbrCoCDepthSurf = nullptr;
	IDirect3DTexture9*			pbrHlMaskTex = nullptr;
	IDirect3DSurface9*			pbrHlMaskSurf = nullptr;
	IDirect3DTexture9*			pbrScatterTex = nullptr;
	IDirect3DSurface9*			pbrScatterSurf = nullptr;
	IDirect3DTexture9*			pbrTileTex[2] = {};
	IDirect3DSurface9*			pbrTileSurf[2] = {};
	IDirect3DTexture9*			pbrGatherFarTex = nullptr;
	IDirect3DSurface9*			pbrGatherFarSurf = nullptr;
	IDirect3DTexture9*			pbrGatherNearTex = nullptr;
	IDirect3DSurface9*			pbrGatherNearSurf = nullptr;
	IDirect3DTexture9*			pbrHistFarTex[2] = {};
	IDirect3DSurface9*			pbrHistFarSurf[2] = {};
	IDirect3DTexture9*			pbrHistNearTex[2] = {};
	IDirect3DSurface9*			pbrHistNearSurf[2] = {};
	IDirect3DTexture9*			pbrHistMetaTex[2] = {};
	IDirect3DSurface9*			pbrHistMetaSurf[2] = {};

	UINT						pbrHalfW = 0, pbrHalfH = 0, pbrTileW = 0, pbrTileH = 0, pbrSpriteCap = 0;
	int							pbrHistIdx = 0;
	bool						pbrTried = false;
	bool						pbrFailed = false;
	bool						pbrLogged = false;
	bool						pbrPrevCamValid = false;
	UINT						pbrLastFrame = 0;
	double						pbrLastTime = -1.0;
	double						pbrAimHoldUntil = 0.0;
	float						pbrAdsBlend = 0.0f;
	float						pbrPipBoyBlend = 0.0f;
	float						pbrDynamicScale = 1.0f;
	float						pbrSmoothedFrameMs = 16.6f;
	D3DXMATRIX					pbrPrevView = {};
	D3DXVECTOR4					pbrPrevProj = { 1.0f, 1.0f, 0.0f, 0.0f };
	D3DXVECTOR3					pbrPrevCamPos = { 0.0f, 0.0f, 0.0f };

	bool	BokehWanted() const { return Bokeh.Bokeh && !bokehFailed; }
	bool	BokehReady();
	bool	BokehScatter(IDirect3DDevice9* Device, IDirect3DBaseTexture9* depth);	// detect + splat into bokehAccum; false: not done
	void	BokehRelease();
	ID3D9NvrExtPipeline*	bokehScatter = nullptr;
	ID3D9NvrExtPipeline*	bokehCombine = nullptr;
	ID3D9NvrExtPipeline*	bokehResolve = nullptr;	// the sprite buffer into bokehTexture (half resolution, RGBA16F)
	IDirect3DTexture9*		bokehTexture = nullptr;
	IDirect3DSurface9*		bokehSurface = nullptr;
	ID3D9NvrExtBuffer*		bokehSprites = nullptr;
	ID3D9NvrExtBuffer*		bokehAccum = nullptr;
	UINT					bokehW = 0, bokehH = 0, bokehMax = 0;
	bool					bokehTried = false;
	bool					bokehFailed = false;
	UINT					bokehFrames = 0;
};
