/* D3D9 entry point. Fail requests explicitly until a renderer is available. */
__declspec(dllexport) long __stdcall OpenAdapter(void *open) {
    return open ? (long)0x8876086a : (long)0x80070057;
}
