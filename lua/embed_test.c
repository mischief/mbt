// SPDX-License-Identifier: ISC
/* A program with the module linked in: require("mbt") needs no .so. */
#include <stdio.h>

#include <lauxlib.h>
#include <lualib.h>

#include "mbt/mbt_lua.h"

int
main(int argc, char **argv)
{
	lua_State *L = luaL_newstate();
	int rv;

	if (L == NULL || argc != 2)
		return 2;
	luaL_openlibs(L);
	luaL_requiref(L, "mbt", luaopen_mbt, 0);
	lua_pop(L, 1);
	/* No C path: a require that searched for mbt.so would fail. */
	lua_getglobal(L, "package");
	lua_pushstring(L, "");
	lua_setfield(L, -2, "cpath");
	lua_pop(L, 1);
	lua_createtable(L, 1, 0);
	lua_pushstring(L, argv[1]);
	lua_rawseti(L, -2, 0);
	lua_setglobal(L, "arg");
	rv = luaL_dofile(L, argv[1]);
	if (rv != LUA_OK)
		fprintf(stderr, "embed: %s\n", lua_tostring(L, -1));
	lua_close(L);
	return rv == LUA_OK ? 0 : 1;
}
