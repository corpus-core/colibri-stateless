// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package capi

// This file exports functions to C, so its preamble may only contain declarations.

// #include <stdlib.h>
// #include <string.h>
// #include "c4go.h"
// int  c4goStorageGet(char* key, uint8_t** data, size_t* len);
// void c4goStorageSet(char* key, uint8_t* data, size_t len);
// void c4goStorageDelete(char* key);
import "C"

import "unsafe"

// Storage keeps the state of the core. The callbacks run under the lock of this package.
type Storage interface {
	Get(key string) ([]byte, bool)
	Set(key string, value []byte)
	Delete(key string)
}

var (
	storage      Storage // the registered storage, guarded by mu
	storagePanic any     // the first panic of a storage callback in the current call, guarded by mu
)

// SetStorage makes s the storage of the core.
func SetStorage(s Storage) {
	mu.Lock()
	defer mu.Unlock()
	registerStorage(s)
}

// SetDefaultStorage makes the result of create the storage of the core, unless there is one.
func SetDefaultStorage(create func() (Storage, error)) error {
	mu.Lock()
	defer mu.Unlock()
	if storage != nil {
		return nil
	}
	s, err := create()
	if err == nil {
		registerStorage(s)
	}
	return err
}

// registerStorage must be called with mu held.
func registerStorage(s Storage) {
	storage = s
	C.c4go_set_storage(
		C.c4go_storage_get_fn(C.c4goStorageGet),
		C.c4go_storage_set_fn(C.c4goStorageSet),
		C.c4go_storage_del_fn(C.c4goStorageDelete))
}

// catchPanic is deferred by the callbacks. locked reports the panic to the caller.
func catchPanic() {
	if r := recover(); r != nil && storagePanic == nil {
		storagePanic = r
	}
}

//export c4goStorageGet
func c4goStorageGet(key *C.char, data **C.uint8_t, size *C.size_t) C.int {
	defer catchPanic()
	value, ok := storage.Get(C.GoString(key))
	if !ok {
		return 0
	}
	if len(value) > 0 {
		*data = (*C.uint8_t)(C.CBytes(value))
		*size = C.size_t(len(value))
	}
	return 1
}

//export c4goStorageSet
func c4goStorageSet(key *C.char, data *C.uint8_t, size C.size_t) {
	defer catchPanic()
	value := make([]byte, int(size))
	copy(value, unsafe.Slice((*byte)(unsafe.Pointer(data)), int(size)))
	storage.Set(C.GoString(key), value)
}

//export c4goStorageDelete
func c4goStorageDelete(key *C.char) {
	defer catchPanic()
	storage.Delete(C.GoString(key))
}
