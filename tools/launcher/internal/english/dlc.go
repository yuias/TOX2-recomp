package english

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"slices"
	"strings"

	"tox2-recomp/tools/launcher/internal/validate"
)

// The downloadable content (DLC) of the Japanese release is a set of small
// archive pairs, USRDIR/<number>/FILEHEADER.EDAT + TLFILE.EDAT, in the game's
// BLJS10188 folder. Its text keys are in neither disc, so their English values
// come from dlcText, Raven's translation. Each .SDBJPN table of a pair is
// rebuilt and appended uncompressed, as for the disc's text.
//
// The launcher reads only DLC files the player has already decrypted, as they
// bring a decrypted disc. It holds no key and decrypts nothing: an encrypted
// (NPD) file is refused.

// dlcPair is one known DLC archive pair: its USRDIR folder and the SHA-256 of
// the decrypted original and of the English build (the DLC English patch v3).
type dlcPair struct {
	sub                  string
	origHeader, origData string
	engHeader, engData   string
}

var dlcPairs = []dlcPair{
	{"107", "aad7218ee1ca3149f0bcd7ffe386e0f3da0aa051ad6764255193f11188e7112d", "aa253d44e3a59133305dc2a4a4879b00d313e9901632ae3d2a641f20ba1dd2a6",
		"25f002ed21532154c83fbe4e0143422349a9ebe6e380f12f0b6e38349ae6fa8e", "91fd5c1820716f9d6e90d4f8e4032dcc2c7c6f5f99390c6a9b4b00a6c97617b9"},
	{"109", "f24a18893ebe4242bf792e20243425cbc44674f3a2b96ccfc1b68cf07ecac55a", "2041fbcec4371460c14a7531ce75d2c46c6042ea34a2748ded17b81e0df8dcec",
		"f2556184d83f5767035d95de9ff7a7c204d4c62642222921eefaf734a5f0b1ee", "c2dd0ad5f28f63119368e4761ad777a0eae468310a54fbd7319b1d3975eb3b4f"},
	{"110", "455648d597d8e41a2fac3dca08643610dc790c1c3ca71c406e4d58cdf00a618d", "daee784df39d565ddb98ded282d2d330edad5184f6f66652400ffe329db261bc",
		"e117d3a113d5ce914f4dad19a8712dc14439c0a372a3839b40b7a84c300502fa", "bdbb2d6a71d319f65d3605165b8b35f834557b3c0f70bfc1922ebca3677fa65e"},
	{"111", "8e401450dd9b06f98d4f2f21476cadaf28fe92b047dbbdf5560208db876d3c7f", "d07870e77276ec264edc75f240ea98f505f223704bd1b76abb66018f45d4d134",
		"52c8b45dc5670ec03c1aad307b378fae7d6e247de6f9592c954ffb996f52a883", "e661eb14d63495f93bf925b71536e0f26b8688944e38d0403583fe985567c556"},
	{"112", "d7ce8c6c065f493609345e69b9fc362b2b38b28c6cd6845850225c6ec2035526", "786ac7fb10b888e8193f9a749321b5f731615e641507b246ee23cc3c5dc6a364",
		"0567b36b15ea0e75380877d02f6f28f546573573ebde9476181c650c0c4eb3d8", "24fdcc60456f0bb8169f9ba9d48a149da380f966bc7727685b806855ca41cf0c"},
	{"122", "a23fcd452e22a5297b5759e3b8080c8d1a690a213676ed904b81ba74c88cc4ee", "2249b495408e48de293b775a124d062c3a61670324a8d2300eb091161b2d64db",
		"191414d328180dd27178e6f911879655cfacc3544319354897bb5c449a691af0", "d91f5b13924485f41cf060716510329ff3d13aa532b83c58df99f8a0780d0fc4"},
	{"123", "494e14455a068b0090ce399e6eb424ee89f39646cf97ff1a67d5611164a83ec4", "4dd384d02de08287f228e1c9f785d456b50da8d4e8ea324056ac9a99dfcdfa68",
		"49bff97d216802b198a1a364864248dbf18d08d68bc4dc6eebcf261ef2bff744", "3b10d9080ef22fa0065bfd9dda3ba3f8ec6ee0e7ba1d02268ffbe902c37881f5"},
	{"124", "c039e81b96834c6ee55ba96facd45f7b3b5c61e49f383e24c0d80041225344e3", "3335a1337ef1ce91a0d5c690a4f2409c95244b93f9f357e3abee82509cdd62ba",
		"3cd5deb4c82fedbe540deee42430fb0b0dead96c7661878ef1a0734592de0d83", "23d3442230316d8223ad003583cc7c4c0b4dfb5551c6bcc01ad944fa3c403fbf"},
	{"127", "4c6b82abe53de358826771410de37ebfdf5b62212f25e0d5abf1fbda45ff35a4", "42feaaea57368c04f3a3afac4d3b1e2c2bb77478af9331c3cd6db757769809a1",
		"aa7e1ab850b0687627ba2b2d1d37838a9f48f9fd2977379f93dcb220039d7d12", "f6892fa4b9cb6a18c87c552067c68dbd6907f10cdccba006a153b2209565315b"},
	{"128", "0bf77814d785187fab1a9efa72f91ed272d4395ed3eea4a4b7f9e1b0c9c2f85d", "d8674d87be8b1a10b61426a6eca2cab4f937e4cd9444d711cad211fab6aa988d",
		"e0f583bfb3b00a86b3e87acfc216ad8ab8bd0e14dc60638c463941a333294ba3", "203ca77c1c4f397e42af9b2e0fa640a81b0411163513596c57c6698e11d5246b"},
	{"133", "1cc471fdde42fc512054b17f6d9d09ae49478a4e562ea63195cdd987f7f77c7b", "4e9f0825aa105c8f44c0fc104521238f1051514d7a55a9cbc1148f9ae77acc34",
		"406ed1c3a0827d94f8e5be74db9c2959def94343cba115a05acf91904e6a1e71", "c9f3bb0380a42c85c0a4e7cd7a55e06096f0378f265cdc2c799359a44615faa9"},
	{"146", "6d4e6d9b304d5862d9eba768a8e685e3d37733594ccaa3216f27c3c08d69de62", "0c63fcdfe3cc93ce89ee04504bf5fc07c2bfbd0d24e2327e662d559363bee4f6",
		"82066a416d0a7cec8585bc66f3d0bf42d1b0b8b94cc73de13985c0b4788705c0", "e651d9c30f682b5fbb26f63b4d0874f816e8e7019ef76ea9cdcfad63a87358a1"},
	{"147", "47f50df18b1feae93c04e93dbf568d56b202a43709b0f991ea7362ece1a5dabe", "5701f1c1fcb134efe2c18e40f40034e93d170ae969ff2b33ec055b1753258e19",
		"f5b9ed1bf420934207793c9e761fe38be1f97b7d2272f1ce480ded6c650e2d6b", "1e653be2ad5d434dfb9062b8093ab44a2c86a5bec49668a6ce2a40f6dfc13015"},
	{"149", "254aef782999ab61421bdb82755e20a261f79cc00ee7d368e008c9e15cedd638", "5093c5c783edff30d2fde1e15b48fccff981e5434d24e6232173c67ff01ed7c8",
		"44f5eec90290d28c379cbd685fdd8691a78030987c90a3d6d1c1384aaabe0b63", "cd07591c70f5e246d3a70045752b7fb07d0ad8d88dfe9a60491af8adb12df19c"},
}

const (
	dlcTitleID = "BLJS10188"
	// maxDLCFile bounds a DLC file read into memory; the largest is under 5 MB.
	maxDLCFile = 64 << 20
)

// ErrEncrypted means a DLC file is still encrypted.
var ErrEncrypted = errors.New("the file is still encrypted (an NPD file); the launcher reads only decrypted DLC")

// DLCFile is one file to write below the DLC folder, by its slash-separated path.
type DLCFile struct {
	Path string
	Data []byte
}

// DLC is the player's DLC with the English text, ready to be written.
type DLC struct {
	// Files are the archive pairs, then ICON0.PNG and PS3LOGO.DAT when present.
	Files  []DLCFile
	params []byte
	// Packs lists the USRDIR folders found, Translated those of them that were
	// rebuilt here (the others were already English), Ignored the folders that
	// are not known DLC.
	Packs, Ignored []string
	Translated     int
}

// dlcRoots are the places of the BLJS10188 folder in what the player selects:
// the folder itself, its parent, or an hdd directory.
var dlcRoots = []string{".", dlcTitleID, "game/" + dlcTitleID, "dev_hdd0/game/" + dlcTitleID}

// OpenDLC checks the player's decrypted DLC in fsys (a folder or the DLC
// English patch's zip) and builds its English text. Each pair must be the
// decrypted original or the English build of a known pack.
func OpenDLC(fsys fs.FS) (*DLC, error) {
	root := ""
	for _, r := range dlcRoots {
		if info, err := fs.Stat(fsys, path.Join(r, "USRDIR")); err == nil && info.IsDir() {
			root = r
			break
		}
	}
	if root == "" {
		return nil, errors.New("no USRDIR folder: select the BLJS10188 folder of the DLC")
	}
	d := &DLC{}
	params, err := readDLCFile(fsys, path.Join(root, "PARAM.SFO"))
	if err != nil {
		return nil, err
	}
	strs, err := validate.SFOStrings(params)
	if err != nil {
		return nil, fmt.Errorf("PARAM.SFO is not valid (%v)", err)
	}
	if strs["TITLE_ID"] != dlcTitleID || strs["CATEGORY"] != "GD" {
		return nil, fmt.Errorf("PARAM.SFO is %s with category %q, not the DLC of %s (category GD)",
			strs["TITLE_ID"], strs["CATEGORY"], dlcTitleID)
	}
	d.params = params

	subs, err := fs.ReadDir(fsys, path.Join(root, "USRDIR"))
	if err != nil {
		return nil, err
	}
	for _, sub := range subs {
		i := slices.IndexFunc(dlcPairs, func(p dlcPair) bool { return p.sub == sub.Name() })
		if !sub.IsDir() || i < 0 {
			d.Ignored = append(d.Ignored, sub.Name())
			continue
		}
		known := dlcPairs[i]
		dir := path.Join(root, "USRDIR", known.sub)
		header, err := readDLCFile(fsys, path.Join(dir, "FILEHEADER.EDAT"))
		if err != nil {
			return nil, err
		}
		data, err := readDLCFile(fsys, path.Join(dir, "TLFILE.EDAT"))
		if err != nil {
			return nil, err
		}
		switch hh, dh := sha(header), sha(data); {
		case hh == known.engHeader && dh == known.engData:
		case hh == known.origHeader && dh == known.origData:
			header, data, err = translateDLC(header, data)
			if err != nil {
				return nil, fmt.Errorf("USRDIR/%s: %w", known.sub, err)
			}
			if sha(header) != known.engHeader || sha(data) != known.engData {
				return nil, fmt.Errorf("USRDIR/%s: the English text came out different from the DLC English patch's build", known.sub)
			}
			d.Translated++
		default:
			return nil, fmt.Errorf("USRDIR/%s: the pair is not a known version of this DLC (a different SHA-256)", known.sub)
		}
		d.Packs = append(d.Packs, known.sub)
		d.Files = append(d.Files,
			DLCFile{"USRDIR/" + known.sub + "/FILEHEADER.EDAT", header},
			DLCFile{"USRDIR/" + known.sub + "/TLFILE.EDAT", data})
	}
	if len(d.Packs) == 0 {
		return nil, errors.New("USRDIR holds none of the DLC packs of this game")
	}
	for _, name := range []string{"ICON0.PNG", "PS3LOGO.DAT"} {
		data, err := readDLCFile(fsys, path.Join(root, name))
		if errors.Is(err, fs.ErrNotExist) {
			continue
		}
		if err != nil {
			return nil, err
		}
		d.Files = append(d.Files, DLCFile{name, data})
	}
	return d, nil
}

func readDLCFile(fsys fs.FS, name string) ([]byte, error) {
	f, err := fsys.Open(name)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	data, err := io.ReadAll(io.LimitReader(f, maxDLCFile+1))
	if err != nil {
		return nil, fmt.Errorf("read %s: %w", name, err)
	}
	if len(data) > maxDLCFile {
		return nil, fmt.Errorf("%s is too large for a DLC file", name)
	}
	if strings.HasPrefix(string(data), "NPD\x00") {
		return nil, fmt.Errorf("%s: %w", name, ErrEncrypted)
	}
	return data, nil
}

func sha(b []byte) string {
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}

// translateDLC rebuilds every .SDBJPN table of a DLC pair with dlcText and
// appends them, in file order, to the data; the tables are stored uncompressed.
func translateDLC(headerData, data []byte) ([]byte, []byte, error) {
	h, err := parseHeader(headerData)
	if err != nil {
		return nil, nil, err
	}
	var blob []byte
	var patches []patch
	for i := 0; i < h.files; i++ {
		e := h.entry(uint32(i))
		if e.ext != "SDBJPN" {
			continue
		}
		table, err := read(byteReaderAt(data), int64(len(data)), e)
		if err != nil {
			return nil, nil, fmt.Errorf("file %d: %w", i, err)
		}
		pairs, err := parseSDB(table)
		if err != nil {
			return nil, nil, fmt.Errorf("file %d: %w", i, err)
		}
		for j, p := range pairs {
			if v, ok := dlcText[p.key]; ok {
				pairs[j] = pair{p.key, v, true}
			}
		}
		built := buildSDB(pairs)
		patches = append(patches, patch{h.entryOffset(uint32(i)), int64(len(built)), int64(len(blob))})
		blob = append(blob, built...)
	}
	return PatchHeader(headerData, patches, int64(len(data))), append(slices.Clone(data), blob...), nil
}

type byteReaderAt []byte

func (b byteReaderAt) ReadAt(p []byte, off int64) (int, error) {
	if off < 0 || off > int64(len(b)) {
		return 0, io.EOF
	}
	n := copy(p, b[off:])
	if n < len(p) {
		return n, io.EOF
	}
	return n, nil
}

// DLCDir is the DLC folder below the hdd directory.
func DLCDir(hddDir string) string {
	return filepath.Join(hddDir, "dev_hdd0", "game", dlcTitleID)
}

// InstallDLC writes the DLC into the DLC folder. Other files there are kept.
// PARAM.SFO is removed first and written last, so an interrupted run leaves no
// folder the game takes for complete.
func InstallDLC(hddDir string, d *DLC) error {
	dir := DLCDir(hddDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	sfo := filepath.Join(dir, "PARAM.SFO")
	if err := os.Remove(sfo); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	for _, f := range append(slices.Clone(d.Files), DLCFile{"PARAM.SFO", d.params}) {
		dst := filepath.Join(dir, filepath.FromSlash(f.Path))
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			return err
		}
		if err := writeFile(dst, func(w io.Writer) error {
			_, err := w.Write(f.Data)
			return err
		}); err != nil {
			return err
		}
	}
	return nil
}
