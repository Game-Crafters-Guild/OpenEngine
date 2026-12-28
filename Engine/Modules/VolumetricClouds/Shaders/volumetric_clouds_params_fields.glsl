// The members of the CloudParams block (VolumetricCloudsParamsUBO.h), in its order. A shader that calls
// volumetric_clouds_density.glsl includes this file inside its own block, so the block has that shader's binding.

    float radius;
    float altitude;
    float thickness;
    int numStepsLight;
    float stepSize;
    float rayOffsetStrength;
    float cloudScale;
    float densityMultiplier;
    float densityOffset;
    float shapeOffsetX;
    float shapeOffsetY;
    float shapeOffsetZ;
    float shapeWeightR;
    float shapeWeightG;
    float shapeWeightB;
    float shapeWeightA;
    float detailNoiseScale;
    float detailNoiseWeight;
    float detailWeightR;
    float detailWeightG;
    float detailWeightB;
    float detailOffsetX;
    float detailOffsetY;
    float detailOffsetZ;
    float lightAbsorptionThroughCloud;
    float lightAbsorptionTowardSun;
    float darknessThreshold;
    float phaseForward;
    float phaseBack;
    float phaseBase;
    float phaseFactor;
    float timeScale;
    float baseSpeed;
    float detailSpeed;
    float sunDirX;
    float sunDirY;
    float sunDirZ;
    float sunColorR;
    float sunColorG;
    float sunColorB;
    float sunIntensity;
    float historyWeight;
    // The noise coordinates of this view's render origin, per noise volume, reduced to one tile in double on
    // the CPU (FillVolumetricCloudsNoiseOrigin). Zero in sector (0,0,0).
    float shapeOriginX;
    float shapeOriginY;
    float shapeOriginZ;
    float detailOriginX;
    float detailOriginY;
    float detailOriginZ;
    float multipleScattering;
    float skyLighting;
    float marchPhase;
