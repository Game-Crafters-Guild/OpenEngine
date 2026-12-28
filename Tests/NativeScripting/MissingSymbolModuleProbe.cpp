// A module that fits this engine and calls a function which this engine does not have. The system refuses to load it.
#include "NativeScripting/UserModuleMark.inl"

extern "C" {

void GE_FunctionOfAnotherEngineVersion(void);

GE_USERAPI int GE_UserModule_Register_v1(const GE_UserModuleHostApi*)
{
    GE_FunctionOfAnotherEngineVersion();
    return 0;
}

} // extern "C"
