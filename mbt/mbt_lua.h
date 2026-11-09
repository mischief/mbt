// SPDX-License-Identifier: ISC
#ifndef MBT_MBT_LUA_H
#define MBT_MBT_LUA_H

#include <lua.h>

/*
 * The require("mbt") module. A program that links libmbt_lua.a statically
 * registers it with luaL_requiref(L, "mbt", luaopen_mbt, 0).
 */
int luaopen_mbt(lua_State *L);

#endif
