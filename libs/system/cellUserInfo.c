#include "cellUserInfo.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "ps3emu/endian.h"
#include "../../runtime/ppu/ppu_memory.h"

s32 cellUserInfoGetList(u32* listNum, CellUserInfoUserList* list, u32* currentUser)
{
    printf("[cellUserInfo] GetList()\n");
    u32* listNum_h = GUEST_PTR(listNum, u32*);
    CellUserInfoUserList* list_h = GUEST_PTR(list, CellUserInfoUserList*);
    u32* currentUser_h = GUEST_PTR(currentUser, u32*);

    if (listNum_h)
        *listNum_h = ps3_bswap32(1);

    if (list_h) {
        memset(list_h, 0, sizeof(CellUserInfoUserList));
        list_h->userId[0] = ps3_bswap32(CELL_USERINFO_DEFAULT_USER_ID);
    }

    if (currentUser_h)
        *currentUser_h = ps3_bswap32(CELL_USERINFO_DEFAULT_USER_ID);

    return CELL_OK;
}
