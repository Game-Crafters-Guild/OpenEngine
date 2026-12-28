// Minimal native module that fits this engine, for NativeScriptManagerTests and ModuleMarkTests.
#include "NativeScripting/UserModuleMark.inl"

extern "C" {

GE_USERAPI int GE_UserModule_Register_v1(const GE_UserModuleHostApi*)
{
    return 0;
}

GE_USERAPI void GE_UserModule_Unregister_v1(const GE_UserModuleHostApi*)
{
}

} // extern "C"
