// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"sync"

	"github.com/corpus-core/colibri-stateless-go/v3/internal/capi"
)

// Storage persists the state of the verifier, mainly the sync committees it verified. The state is
// trusted when it is read again, so nobody else may be able to write to it.
//
// The core calls these methods while it holds the lock of this package: they must not call
// functions of this package, or the program deadlocks. They are never called concurrently. An error
// ends the request which needed the storage.
type Storage interface {
	// Get returns the value of key. If there is none, the error must match [fs.ErrNotExist]. The
	// value is copied before the next call.
	Get(key string) ([]byte, error)
	// Set stores value. The storage owns the slice.
	Set(key string, value []byte) error
	// Delete removes key. A missing key is not an error.
	Delete(key string) error
}

// RegisterStorage sets the storage of the whole process. Call it before all other functions of this
// package, including [New]: they select the default storage if there is none.
//
// The default is a [FileStorage] in the directory given by the environment variable C4_STATES_DIR,
// or else in colibri/states below [os.UserCacheDir]. It is an error if neither is available.
func RegisterStorage(storage Storage) error {
	if storage == nil {
		return errors.New("colibri: the storage must not be nil")
	}
	capi.SetStorage(storage)
	return nil
}

// useDefaultStorage registers the default storage unless a storage is registered already.
func useDefaultStorage() error {
	return capi.SetDefaultStorage(func() (capi.Storage, error) { return NewFileStorage("") })
}

// MemoryStorage keeps the state in memory. The zero value is ready to use.
type MemoryStorage struct {
	mu     sync.Mutex
	values map[string][]byte
}

// Get implements [Storage].
func (s *MemoryStorage) Get(key string) ([]byte, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	value, ok := s.values[key]
	if !ok {
		return nil, fs.ErrNotExist
	}
	return value, nil
}

// Set implements [Storage].
func (s *MemoryStorage) Set(key string, value []byte) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.values == nil {
		s.values = map[string][]byte{}
	}
	s.values[key] = value
	return nil
}

// Delete implements [Storage].
func (s *MemoryStorage) Delete(key string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	delete(s.values, key)
	return nil
}

// FileStorage keeps every value in a file of its own. Create it with [NewFileStorage]; the zero
// value is not valid.
type FileStorage struct {
	dir string
}

// NewFileStorage uses dir, which is created if needed. An empty dir selects the default directory,
// see [RegisterStorage].
func NewFileStorage(dir string) (*FileStorage, error) {
	if dir == "" {
		dir = os.Getenv("C4_STATES_DIR")
	}
	if dir == "" {
		cache, err := os.UserCacheDir()
		if err != nil {
			return nil, fmt.Errorf("colibri: no default storage directory, set C4_STATES_DIR or call RegisterStorage: %w", err)
		}
		dir = filepath.Join(cache, "colibri", "states")
	}
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, fmt.Errorf("colibri: create storage directory: %w", err)
	}
	return &FileStorage{dir: dir}, nil
}

// path returns the file of key. Characters which could leave the directory are replaced.
func (s *FileStorage) path(key string) string {
	name := strings.Map(func(r rune) rune {
		switch {
		case r >= 'a' && r <= 'z', r >= 'A' && r <= 'Z', r >= '0' && r <= '9', r == '_', r == '-':
			return r
		}
		return '_'
	}, key)
	return filepath.Join(s.dir, name)
}

// Get implements [Storage].
func (s *FileStorage) Get(key string) ([]byte, error) {
	return os.ReadFile(s.path(key))
}

// Set implements [Storage]. The file is replaced atomically, so other processes never read a
// partial value.
func (s *FileStorage) Set(key string, value []byte) error {
	tmp, err := os.CreateTemp(s.dir, ".tmp-*")
	if err != nil {
		return err
	}
	_, err = tmp.Write(value)
	if closeErr := tmp.Close(); err == nil {
		err = closeErr
	}
	if err == nil {
		err = os.Rename(tmp.Name(), s.path(key))
	}
	if err != nil {
		os.Remove(tmp.Name())
	}
	return err
}

// Delete implements [Storage].
func (s *FileStorage) Delete(key string) error {
	err := os.Remove(s.path(key))
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	return err
}
