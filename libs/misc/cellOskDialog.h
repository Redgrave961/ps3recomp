#ifndef PS3RECOMP_CELL_OSK_DIALOG_H
#define PS3RECOMP_CELL_OSK_DIALOG_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CELL_OSK_ERROR_NOT_INITIALIZED          0x8002B301
#define CELL_OSK_ERROR_DIALOG_NOT_LOADED        0x8002B304

typedef struct CellOskDialogInputFieldInfo CellOskDialogInputFieldInfo;
typedef struct CellOskDialogCallbackReturnParam CellOskDialogCallbackReturnParam;
typedef struct CellOskDialogParam CellOskDialogParam;

s32 cellOskDialogLoadAsync(u32 container,
                           const CellOskDialogParam* dialogParam,
                           const CellOskDialogInputFieldInfo* inputFieldInfo);
s32 cellOskDialogUnloadAsync(CellOskDialogCallbackReturnParam* result);

s32 cellOskDialogAbort(void);

s32 cellOskDialogSetInitialKeyLayout(u32 layout);
s32 cellOskDialogSetLayoutMode(u32 mode);

#ifdef __cplusplus
}
#endif

#endif
