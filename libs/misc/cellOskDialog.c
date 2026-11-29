#include "cellOskDialog.h"
#include <stdio.h>

s32 cellOskDialogLoadAsync(u32 container,
                           const CellOskDialogParam* dialogParam,
                           const CellOskDialogInputFieldInfo* inputFieldInfo)
{
    return CELL_OSK_ERROR_NOT_INITIALIZED;
}

s32 cellOskDialogUnloadAsync(CellOskDialogCallbackReturnParam* result)
{
    return CELL_OSK_ERROR_NOT_INITIALIZED;
}

s32 cellOskDialogAbort(void)
{
    printf("[cellOskDialog] Abort()\n");
    return CELL_OSK_ERROR_DIALOG_NOT_LOADED;
}

s32 cellOskDialogSetInitialKeyLayout(u32 layout)
{
    printf("[cellOskDialog] SetInitialKeyLayout(%u)\n", layout);
    return CELL_OK;
}

s32 cellOskDialogSetLayoutMode(u32 mode)
{
    printf("[cellOskDialog] SetLayoutMode(%u)\n", mode);
    return CELL_OK;
}
