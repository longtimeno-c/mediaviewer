/* Copyright (C) 2026 longtimeno-c
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The phone's collections (docs/plans/albums.md §0, §7): albums, and the suggestions the owner
 * kept, over src/album's model and store. The phone's twin of the desktop's mv_albums_call
 * (src/abi/album_abi.cpp): the same JSON verbs and the same answers, so the two stay one language,
 * less what only a computer can do (a folder as an album, Local search's own suggestions).
 *
 * One store is one file, named by the caller (one per library: Application Support/albums/
 * albums-<library id>.json), written whole through an atomic replace after every edit. It never
 * writes, moves or renames a media file.
 *
 * Items are named as the desktop's viewer names them:
 *   remote:<server 16 hex>/<root 16 hex>/<relative path>   a file on a paired server (or the sample)
 *   photos:<PHAsset local identifier>                      an item in this phone's Photos
 * The phone has no files of its own to refer to, so a plain path is refused.
 *
 * Request: {"do":"<verb>", ...}. Verbs and their answers:
 *   list                                  {"albums":[{id,name,count,cover,cover_entry,cover_chosen,kind,origin,
 *                                          first,last,place,pinned}],"deleted":[{id,name,count}],"read_only":b}
 *                                          live collections pinned first, then the owner's order, then by name.
 *                                          cover_chosen: the cover is the one the album stores (Make Cover, or a
 *                                          kept suggestion's), not its first item standing in: the phone puts
 *                                          another in place of a first item blurred for sensitive content (#833)
 *   items     id                          {"id","name","cover":entry,"items":[{entry,path,name,state}],"missing":0}
 *                                          state is "remote": the phone resolves each item against its catalogue
 *   containing path                       {"albums":[ids]}
 *   pending   suggestions:[s]             {"ids":[each one's stable id],"pending":[indices not yet answered]}
 *   create    name, items?                {"id","entries"?}
 *   rename    id, name                    {}
 *   delete / restore  id                  {}
 *   add       id, items                   {"entries":[ids, in the order given]}
 *   remove    id, entries                 {}
 *   move      id, entry, before?          {}          before "" or absent: to the end
 *   cover     id, entry?                  {}          "" or absent: the first item
 *   pin       id, pinned                  {}
 *   order     id, before?                 {}          among collections; "" or absent: to the end
 *   keep      suggestion                  {"id"}
 *   dismiss   suggestion                  {}
 * A suggestion: {"kind","first","last","place","people":[..],"name","items":[item names],"cover":index}.
 *
 * Threads: every call reads or writes the file and so belongs on a worker thread. Safe from several
 * threads at once; one store's calls are serialised. */
#ifndef MV_MOBILE_ALBUMS_H
#define MV_MOBILE_ALBUMS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MV_ALBUMS_OK 0
/* Not a request of ours, an unknown verb, collection or entry, or an argument outside the limits. */
#define MV_ALBUMS_INVALID 1
/* The file could not be written (or read): nothing changed. */
#define MV_ALBUMS_IO 2
/* The file is unreadable or of another format: it is kept as it is, never overwritten, and every
 * edit is refused until it is moved aside. Reading verbs still answer (from an empty state). */
#define MV_ALBUMS_READ_ONLY 3
#define MV_ALBUMS_INTERNAL 4

/* Runs one verb on the store in `store_file` (UTF-8, absolute; its folder is made on the first
 * save). *out_json is set to a NUL-terminated answer, which the caller frees with
 * mv_mobile_albums_free, on MV_ALBUMS_OK only (NULL otherwise). */
int32_t mv_mobile_albums_call(const char* store_file, const char* request_json, char** out_json);
void mv_mobile_albums_free(char* json);

/* Bumped on every change to any store this process opened, so a screen reloads only when it must. */
uint64_t mv_mobile_albums_generation(void);

/* Forget: closes the store and deletes its file (the library is gone from this phone). MV_ALBUMS_OK
 * when there is no file afterwards. */
int32_t mv_mobile_albums_forget(const char* store_file);

#ifdef __cplusplus
}
#endif
#endif
