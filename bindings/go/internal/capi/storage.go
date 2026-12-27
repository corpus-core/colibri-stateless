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

import (
	"errors"
	"fmt"
	"io/fs"
	"unsafe"
)

// Storage keeps the state of the core. The callbacks run under the lock of this package.
type Storage interface {
	Get(key string) ([]byte, error)
	Set(key string, value []byte) error
	Delete(key string) error
}

var (
	storage    Storage // the registered storage, guarded by mu
	storageErr error   // the first failure of the storage in the current call, guarded by mu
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

// useStorage runs fn unless the storage failed before in the same call into the core: the core takes
// a failed read for a missing value and could replace the stored state by a new one. A panic must
// not unwind through C frames, so it becomes an error as well.
func useStorage(action string, key *C.char, fn func(key string) error) {
	if storageErr != nil {
		return
	}
	name := C.GoString(key)
	defer func() {
		if r := recover(); r != nil {
			storageErr = fmt.Errorf("storage: %s %s: panic: %v", action, name, r)
		}
	}()
	if err := fn(name); err != nil {
		storageErr = fmt.Errorf("storage: %s %s: %w", action, name, err)
	}
}

//export c4goStorageGet
func c4goStorageGet(key *C.char, data **C.uint8_t, size *C.size_t) (found C.int) {
	useStorage("get", key, func(key string) error {
		value, err := storage.Get(key)
		if errors.Is(err, fs.ErrNotExist) {
			return nil
		}
		if err != nil {
			return err
		}
		if len(value) > 0 {
			*data = (*C.uint8_t)(C.CBytes(value))
			*size = C.size_t(len(value))
		}
		found = 1
		return nil
	})
	return found
}

//export c4goStorageSet
func c4goStorageSet(key *C.char, data *C.uint8_t, size C.size_t) {
	useStorage("set", key, func(key string) error {
		value := make([]byte, int(size))
		copy(value, unsafe.Slice((*byte)(unsafe.Pointer(data)), int(size)))
		return storage.Set(key, value)
	})
}

//export c4goStorageDelete
func c4goStorageDelete(key *C.char) {
	useStorage("delete", key, func(key string) error { return storage.Delete(key) })
}
