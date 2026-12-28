// The water material of a mesh at its own still level: the shared water shading with the sheet's inputs. Its material
// sets enableTransmission, so the mesh draws after the opaque scene and refracts the scene grab. It reflects the
// environment and the sky, and gets no screen-space reflections.
// A StandardPBR material file that omits roughness or subsurfaceColor takes the factory PBR value on load (0.5 and a
// red), not the default below, so a material on this surface states both, as Materials/Water/Lake.material does.
//
// @property color waterColor "Color" default=0.03,0.045,0.08 group=Water tooltip="The color of deep water."
// @property color scatterColor "Color From Above" default=0.006,0.011,0.045 group=Water tooltip="Deep water color when you look straight down. Added to Color."
// @property color shallowColor "Shallow Color" default=0.42,0.75,0.69 group=Water tooltip="The tint of shallow water near the shore."
// @property float clarity "Clarity" default=3.3 range=0.1,100 group=Water tooltip="How far you see into the water, in meters. Deeper water fades to the water color."
// @property float refraction "Refraction" default=1.5 range=0,4 group=Water tooltip="How much the ripples bend what you see under the water."
// @property float roughness "Roughness" default=0.05 range=0,1 group=Water tooltip="How blurred the reflections are."
// @property float rippleStrength "Strength" default=0.5 range=0,2 group=Ripples tooltip="How much the ripples tilt the surface in a wind of 6 m/s or more. A lighter wind gives calmer water; still air or 0 makes a mirror-flat surface."
// @property float rippleSize "Size" default=2 range=0.1,20 group=Ripples tooltip="The length of the longest ripples, in meters. Shorter ripples, down to a 25th of this length, move on them."
// @property color foamColor "Color" default=1,0.996,0.972 group=Foam tooltip="The color of the shore foam."
// @property float foamAmount "Amount" default=0.5 range=0,4 group=Foam tooltip="How much foam forms at the shore. 0 removes the foam."
// @property float shoreFoamDepth "Shore Depth" default=0.3 range=0,5 group=Foam tooltip="Foam forms where the water is shallower than this, in meters."
// @property bool depthFromMesh "From Mesh" default=true group=Depth tooltip="On: the V coordinate of the mesh's first UV set is the depth in meters, as a Fit To Banks fill writes it. Turn it off for any other mesh: the water is then deep everywhere and shows no shore foam."
// @property color grazingColor default=0,0.0039,0.169 hidden
// @property color shadowColor default=0,0.00135,0.085 hidden
// @property color subsurfaceColor default=0.0885,0.497,0.456 hidden
// @property color absorption default=3,1,1.17 hidden
// @property float specular default=1 hidden
// @property float foamScale default=0.25 hidden
// @property float foamFeather default=0.8 hidden
// @property float fresnelPower default=5 hidden
// @property float reflectionStrength default=1 hidden
// @property float waterIor default=1.333 hidden
// @property float subsurfaceStrength default=1 hidden
// @property float shoreFoamStrength default=0.75 hidden
// @property float subsurfaceDepth default=10 hidden
// @property float subsurfaceDepthPower default=2.5 hidden
// @property float subsurfaceSun default=0.2 hidden
// @property float subsurfaceSunFalloff default=5 hidden
// @property float shallowClarityDistance default=8 hidden
// @property float shallowClarityFloor default=0.22 hidden
// @property float gustAmount default=0.8 hidden
// @property float intersectionFoamDepth default=0.25 hidden
// @property float intersectionFoamStrength default=0.5 hidden
// @property color transmissionColor default=1,1,1 hidden
// @property float transmissionWeight default=1 hidden

#include "Water/water_shading.glsl"
#include "Water/water_sheet_source.glsl"

// The look of the material. The look's lanes are those of Water/water_shading.glsl's WaterLook.
WaterSheetSettings WaterSheetMaterialSettings()
{
    WaterSheetSettings settings;
    settings.Look.Deep = vec4(Props.waterColor, 1.0);
    settings.Look.Diffuse = vec4(Props.scatterColor, 1.0);
    settings.Look.Grazing = vec4(Props.grazingColor, 1.0);
    settings.Look.Shadow = vec4(Props.shadowColor, 1.0);
    settings.Look.Shallow = vec4(Props.shallowColor, 1.0);
    settings.Look.Subsurface = vec4(Props.subsurfaceColor, 1.0);
    settings.Look.Foam = vec4(Props.foamColor, 1.0);
    // Clarity is the view distance at which the green channel of the default absorption keeps e^-1 of the light.
    settings.Look.Fog = vec4(Props.absorption / max(Props.clarity, 0.1), Props.refraction);
    float rippleSize = max(Props.rippleSize, 0.001);
    settings.Look.Surface = vec4(Props.rippleStrength, 1.0 / rippleSize, Props.roughness, Props.specular);
    settings.RippleSize = rippleSize;
    settings.GustAmount = Props.gustAmount;
    settings.Look.FoamDetail = vec4(Props.foamAmount, max(Props.foamScale, 0.01), max(Props.foamFeather, 0.001), 0.0);
    settings.Look.Bubbles = vec4(0.0, 0.0, 0.5, Props.fresnelPower);
    settings.Look.Optics = vec4(Props.reflectionStrength, 1.0, Props.waterIor, Props.subsurfaceStrength);
    settings.DepthFogFalloff = vec4(0.0, 0.0, 1.0, 0.0);
    settings.ShallowClarity = vec2(Props.shallowClarityDistance, Props.shallowClarityFloor);
    settings.ShorelineFoam = vec2(Props.shoreFoamDepth, Props.shoreFoamStrength);
    settings.SubsurfaceDepth = vec2(Props.subsurfaceDepth, Props.subsurfaceDepthPower);
    settings.SubsurfaceLobe = vec3(0.0, Props.subsurfaceSun, Props.subsurfaceSunFalloff);
    settings.IntersectionFoam = vec2(Props.intersectionFoamDepth, Props.intersectionFoamStrength);
    settings.DepthFromMesh = Props.depthFromMesh;
    return settings;
}

SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    WaterSheetLight light;
    light.SunDirection = normalize(-Light.uLightDirWorld.xyz);
    light.SunColor = Light.uLightColorWorld.rgb * Light.uLightDirWorld.w;
    light.Ambient = Light.uAmbient.xyz * Light.uAmbient.w;
    light.Time = Light.uTimeParams.x;
    light.RippleTime = Light.uTimeParams.y;
    light.Wind = Light.uWind.xy;
    SurfaceOutput o = WaterShade(sIn, WaterSheetInputs(sIn, WaterSheetMaterialSettings(), light));
    // WaterShade refracts the grab itself, so the adapter's glass lobe stays off. The material's transmission weight
    // of 1 is for the shadow pass only: the water lets the sun through to its bed.
    o.transmissionWeight = 0.0;
    return o;
}
