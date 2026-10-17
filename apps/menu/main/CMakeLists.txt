idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
)

# Build a RAM-only game ELF as part of the normal build (no external scripts).
set(RAM_GAME_DIR ${CMAKE_BINARY_DIR}/ram_game)
set(RAM_GAME_OBJ ${RAM_GAME_DIR}/game.o)
set(RAM_GAME_LIBC_OBJ ${RAM_GAME_DIR}/game_libc_stubs.o)
set(RAM_GAME_ELF ${RAM_GAME_DIR}/game_ram.elf)
set(RAM_GAME_MAP ${RAM_GAME_DIR}/game_ram.map)
set(RAM_GAME_LIBC_SRC ${CMAKE_CURRENT_LIST_DIR}/../../../bios/main/game_libc_stubs.c)

# -fno-tree-loop-distribute-patterns: GCC can otherwise recognize simple copy/fill loops and
# silently rewrite them into calls to memcpy/memset, which don't exist in a -nostdlib build.
# game_libc_stubs.c (shared, in bios/main) links in real implementations of those three symbols
# as a second line of defense for patterns this flag alone doesn't catch (e.g. large struct/array
# copies), since games have no libc to provide them.
add_custom_command(
    OUTPUT ${RAM_GAME_ELF} ${RAM_GAME_OBJ} ${RAM_GAME_LIBC_OBJ} ${RAM_GAME_MAP}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${RAM_GAME_DIR}
    COMMAND ${CMAKE_C_COMPILER} -c ${CMAKE_CURRENT_LIST_DIR}/game.c -o ${RAM_GAME_OBJ}
            -Os -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns
            -mtext-section-literals -mlongcalls
            -fdata-sections -ffunction-sections
            -I ${CMAKE_CURRENT_LIST_DIR}
            -I ${CMAKE_CURRENT_LIST_DIR}/../../../bios/main
    COMMAND ${CMAKE_C_COMPILER} -c ${RAM_GAME_LIBC_SRC} -o ${RAM_GAME_LIBC_OBJ}
            -Os -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns
            -mtext-section-literals -mlongcalls
            -fdata-sections -ffunction-sections
    COMMAND ${CMAKE_C_COMPILER} -nostdlib
            -Wl,-e,game_entry -Wl,--gc-sections -Wl,-Map=${RAM_GAME_MAP}
            -T ${CMAKE_CURRENT_LIST_DIR}/../ram_game.ld
            ${RAM_GAME_OBJ} ${RAM_GAME_LIBC_OBJ} -lm -lgcc -o ${RAM_GAME_ELF}
    DEPENDS ${CMAKE_CURRENT_LIST_DIR}/game.c
            ${CMAKE_CURRENT_LIST_DIR}/bios.h
            ${CMAKE_CURRENT_LIST_DIR}/../ram_game.ld
            ${RAM_GAME_LIBC_SRC}
    VERBATIM
)

add_custom_target(ram_game ALL DEPENDS ${RAM_GAME_ELF})

