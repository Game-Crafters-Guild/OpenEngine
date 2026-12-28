// The entry of a test module that fits this engine and refuses its registration: the manager loads its image and takes
// it out again.
#include "NativeScripting/UserModuleMark.inl"

extern "C"
{
GE_USERAPI int GE_UserModule_Register_v1(const GE_UserModuleHostApi*) { return 17; }

GE_USERAPI void GE_UserModule_Unregister_v1(const GE_UserModuleHostApi*) {}
}
