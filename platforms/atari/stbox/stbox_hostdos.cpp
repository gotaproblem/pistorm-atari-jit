// SPDX-License-Identifier: MIT
/*
 * stbox_hostdos.cpp - the box's own HOSTDOS engine.
 *
 * hostdos.cpp keeps its whole state in file statics: one set of drives,
 * one guest-memory interface, one table of open files, searches and
 * current directories. That is the main machine's. Under APJ-OS the ST Box
 * runs beside it in the same process, and handing the box that same
 * engine would point the main machine's HOSTDOS at the box's RAM (and
 * close its files on every box boot).
 *
 * So the box compiles the engine a second time, under its own names:
 * another translation unit, therefore another set of statics - a second,
 * independent instance with not one line of the engine changed. stbox_nf.c
 * calls these; nothing else does. stboxmetal and the stbox harness link
 * this too, so all three run the same box-side code.
 */
#define hostdos_init            stbox_hostdos_init
#define hostdos_note_mint       stbox_hostdos_note_mint
#define hostdos_call            stbox_hostdos_call
#define hostdos_gemdos_to_host  stbox_hostdos_gemdos_to_host

#include "../network/hostdos.cpp"
