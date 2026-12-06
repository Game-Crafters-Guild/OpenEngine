#version 450
// Test-only: a fragment stage that declares 64-bit floats, for the refusal on a device that reports none.

layout(location = 0) out vec4 outColor;

void main()
{
    precise double shifted = double(gl_FragCoord.x) + 16777216.0LF;
    outColor = vec4(float(shifted - 16777216.0LF), 0.0, 0.0, 1.0);
}
