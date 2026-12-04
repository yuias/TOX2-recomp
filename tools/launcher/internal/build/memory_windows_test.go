package build

import "testing"

func TestPhysicalMemory(t *testing.T) {
	ram, err := PhysicalMemory()
	if err != nil {
		t.Fatal(err)
	}
	// Any machine that runs Windows 10 x64 has more than 1 GiB.
	if ram < 1<<30 {
		t.Errorf("PhysicalMemory = %d bytes", ram)
	}
}
