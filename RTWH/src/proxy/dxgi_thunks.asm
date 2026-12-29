; Auto-generated style x64 thunks for the dxgi.dll proxy.
; Each exported DXGI entry point jumps through a function pointer resolved from
; %SystemRoot%\System32\dxgi.dll by dxgi_proxy.cpp.

EXTERN p_ApplyCompatResolutionQuirking:QWORD
EXTERN p_CompatString:QWORD
EXTERN p_CompatValue:QWORD
EXTERN p_DXGID3D10CreateDevice:QWORD
EXTERN p_DXGID3D10CreateLayeredDevice:QWORD
EXTERN p_DXGID3D10GetLayeredDeviceSize:QWORD
EXTERN p_DXGID3D10RegisterLayers:QWORD
EXTERN p_DXGIDeclareAdapterRemovalSupport:QWORD
EXTERN p_DXGIDisableVBlankVirtualization:QWORD
EXTERN p_DXGIDumpJournal:QWORD
EXTERN p_DXGIGetDebugInterface1:QWORD
EXTERN p_DXGIReportAdapterConfiguration:QWORD
EXTERN p_PIXBeginCapture:QWORD
EXTERN p_PIXEndCapture:QWORD
EXTERN p_PIXGetCaptureState:QWORD
EXTERN p_SetAppCompatStringPointer:QWORD
EXTERN p_UpdateHMDEmulationStatus:QWORD

.CODE

THUNK MACRO name
name PROC
    jmp qword ptr [p_&name]
name ENDP
ENDM

THUNK ApplyCompatResolutionQuirking
THUNK CompatString
THUNK CompatValue
THUNK DXGID3D10CreateDevice
THUNK DXGID3D10CreateLayeredDevice
THUNK DXGID3D10GetLayeredDeviceSize
THUNK DXGID3D10RegisterLayers
THUNK DXGIDeclareAdapterRemovalSupport
THUNK DXGIDisableVBlankVirtualization
THUNK DXGIDumpJournal
THUNK DXGIGetDebugInterface1
THUNK DXGIReportAdapterConfiguration
THUNK PIXBeginCapture
THUNK PIXEndCapture
THUNK PIXGetCaptureState
THUNK SetAppCompatStringPointer
THUNK UpdateHMDEmulationStatus

END
