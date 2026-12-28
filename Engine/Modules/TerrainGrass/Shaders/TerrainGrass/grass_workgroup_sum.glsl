// The placement and planning kernels use 64 and 256 lanes, both powers of four.
// Each step reads four disjoint rows before replacing the first.
shared uint sGrassSums[gl_WorkGroupSize.x];

// Every lane calls this. Only lane zero can read its result before another barrier.
void SumGrassCounts(uint value)
{
    uint lane = gl_LocalInvocationID.x;
    sGrassSums[lane] = value;
    for (uint stride = gl_WorkGroupSize.x / 4u; stride > 0u; stride /= 4u)
    {
        barrier();
        if (lane < stride)
        {
            uint low = sGrassSums[lane] + sGrassSums[lane + stride];
            uint high = sGrassSums[lane + stride * 2u] + sGrassSums[lane + stride * 3u];
            sGrassSums[lane] = low + high;
        }
    }
}
