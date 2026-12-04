package output

import (
	"bytes"
	"debug/pe"
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

// VerifyImports reads every .exe and .dll directly inside binDir and fails
// when one of them imports a DLL that is in neither binDir nor one of
// systemDirs. API set names (api-ms-win-*, ext-ms-*) are resolved by the
// loader and are skipped. Delay-load imports are not read; the shipped files
// have none. The names come from the import directory itself because
// pe.File.ImportedLibraries is a stub that returns nothing.
//
// It is the check that a copied C++ runtime DLL set is complete, so a missing
// DLL is reported by the launcher instead of as a start-up failure on the
// player's machine.
func VerifyImports(binDir string, systemDirs []string) error {
	local, err := dirNames(binDir)
	if err != nil {
		return err
	}
	systems := make([]map[string]string, len(systemDirs))
	for i, dir := range systemDirs {
		if systems[i], err = dirNames(dir); err != nil {
			return err
		}
	}

	missing := map[string][]string{} // import name -> importing files
	for name := range local {
		if !strings.HasSuffix(name, ".exe") && !strings.HasSuffix(name, ".dll") {
			continue
		}
		file, err := pe.Open(filepath.Join(binDir, local[name]))
		if err != nil {
			return fmt.Errorf("read the imports of %s: %w", local[name], err)
		}
		imports, err := importedLibraries(file)
		file.Close()
		if err != nil {
			return fmt.Errorf("read the imports of %s: %w", local[name], err)
		}
		for _, imp := range imports {
			imp = strings.ToLower(imp)
			if isAPISet(imp) || has(local, imp) {
				continue
			}
			found := false
			for _, sys := range systems {
				if has(sys, imp) {
					found = true
					break
				}
			}
			if !found {
				missing[imp] = append(missing[imp], local[name])
			}
		}
	}
	if len(missing) == 0 {
		return nil
	}
	names := make([]string, 0, len(missing))
	for imp := range missing {
		names = append(names, imp)
	}
	sort.Strings(names)
	parts := make([]string, len(names))
	for i, imp := range names {
		importers := missing[imp]
		sort.Strings(importers)
		parts[i] = fmt.Sprintf("%s (imported by %s)", imp, strings.Join(importers, ", "))
	}
	return fmt.Errorf("the placed game would not start; these DLLs are missing: %s", strings.Join(parts, "; "))
}

// dirNames returns the files of dir keyed by lower-case name, with the real
// name as value. Windows file names ignore case, so imports are matched that way.
func dirNames(dir string) (map[string]string, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	names := make(map[string]string, len(entries))
	for _, e := range entries {
		if !e.IsDir() {
			names[strings.ToLower(e.Name())] = e.Name()
		}
	}
	return names, nil
}

func has(m map[string]string, key string) bool {
	_, ok := m[key]
	return ok
}

// importedLibraries returns the DLL names in the import directory of f. The
// loader needs all of them before the entry point runs, including those
// imported only by ordinal.
func importedLibraries(f *pe.File) ([]string, error) {
	var dir pe.DataDirectory
	switch oh := f.OptionalHeader.(type) {
	case *pe.OptionalHeader64:
		if oh.NumberOfRvaAndSizes > pe.IMAGE_DIRECTORY_ENTRY_IMPORT {
			dir = oh.DataDirectory[pe.IMAGE_DIRECTORY_ENTRY_IMPORT]
		}
	case *pe.OptionalHeader32:
		if oh.NumberOfRvaAndSizes > pe.IMAGE_DIRECTORY_ENTRY_IMPORT {
			dir = oh.DataDirectory[pe.IMAGE_DIRECTORY_ENTRY_IMPORT]
		}
	}
	if dir.VirtualAddress == 0 {
		return nil, nil
	}

	var names []string
	// An import descriptor is 20 bytes; the table ends with an all-zero one.
	// Name is the RVA at offset 12.
	for rva := dir.VirtualAddress; ; rva += 20 {
		desc, err := readRVA(f, rva, 20)
		if err != nil {
			return nil, err
		}
		if allZero(desc) {
			return names, nil
		}
		name, err := readCString(f, binary.LittleEndian.Uint32(desc[12:16]))
		if err != nil {
			return nil, err
		}
		names = append(names, name)
	}
}

// sectionFor returns the data of the section that holds rva and the offset of
// rva inside it.
func sectionFor(f *pe.File, rva uint32) (data []byte, offset uint32, err error) {
	for _, s := range f.Sections {
		if s.Offset != 0 && rva >= s.VirtualAddress && rva-s.VirtualAddress < max(s.VirtualSize, s.Size) {
			data, err = s.Data()
			return data, rva - s.VirtualAddress, err
		}
	}
	return nil, 0, fmt.Errorf("RVA 0x%x is outside every section", rva)
}

func readRVA(f *pe.File, rva uint32, n int) ([]byte, error) {
	data, off, err := sectionFor(f, rva)
	if err != nil {
		return nil, err
	}
	if uint64(off)+uint64(n) > uint64(len(data)) {
		return nil, fmt.Errorf("the import table at RVA 0x%x is cut off", rva)
	}
	return data[off : off+uint32(n)], nil
}

func readCString(f *pe.File, rva uint32) (string, error) {
	data, off, err := sectionFor(f, rva)
	if err != nil {
		return "", err
	}
	if int(off) > len(data) {
		return "", fmt.Errorf("the string at RVA 0x%x is cut off", rva)
	}
	end := bytes.IndexByte(data[off:], 0)
	if end < 0 {
		return "", fmt.Errorf("the string at RVA 0x%x is not terminated", rva)
	}
	return string(data[off : int(off)+end]), nil
}

func allZero(b []byte) bool {
	for _, v := range b {
		if v != 0 {
			return false
		}
	}
	return true
}

// isAPISet reports whether a lower-case DLL name is a virtual API set, which
// the loader maps to a system DLL and which has no file of that name.
func isAPISet(name string) bool {
	return strings.HasPrefix(name, "api-ms-win-") || strings.HasPrefix(name, "ext-ms-")
}
