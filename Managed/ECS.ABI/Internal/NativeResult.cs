namespace GameEngine.ECS.Internal
{
    /// <summary>
    /// Native ABI result codes matching <c>GE_Result</c> in
    /// <c>Engine/Include/Scripting/ScriptingABI.h</c>.
    /// </summary>
    internal enum NativeResult : int
    {
        Ok = 0,
        Fail = -1,
        InvalidArg = -2,
        NotFound = -3,
        NotInitialized = -4,
        AlreadyInitialized = -5,
        BufferFull = -6,
        Busy = -7,
    }
}
