package protocol

import (
	"strings"
	"testing"
)

func hp(c byte) *string { s := strings.Repeat(string(c), 64); return &s }

const guid = "{0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0}"

func TestObjectRefValidate(t *testing.T) {
	ok := []ObjectRef{{"track", guid}, {"tempo", "tempo"}, {"tracklist", "tracklist"}, {"master", "master"}, {"render", guid}}
	for _, o := range ok {
		if err := o.Validate(); err != nil {
			t.Errorf("%v: %v", o, err)
		}
	}
	bad := []ObjectRef{{"track", "abc"}, {"tempo", "x"}, {"media", "x"}, {"", ""}, {"render", "render"}}
	for _, o := range bad {
		if o.Validate() == nil {
			t.Errorf("%v accepted", o)
		}
	}
}

func TestValidateSubmit(t *testing.T) {
	op := func(kind string, before, after *string) Op {
		return Op{OpID: "o", Kind: kind, ObjectType: "track", ObjectID: guid, BeforeHash: before, AfterHash: after}
	}
	rev := "r"
	undo := op("undo", hp('a'), hp('b'))
	undo.RevertsOpID = &rev
	renderDelete := Op{OpID: "o", Kind: "delete", ObjectType: "render", ObjectID: guid, BeforeHash: hp('a')}
	valid := []Op{op("create", nil, hp('a')), op("edit", hp('a'), hp('b')), op("delete", hp('a'), nil), undo, op("restore", nil, hp('a')), renderDelete}
	for _, o := range valid {
		if err := ValidateSubmit(&OpSubmit{TxID: "t", Ops: []Op{o}}, 10); err != nil {
			t.Errorf("%s: %v", o.Kind, err)
		}
	}

	seqSet := op("edit", hp('a'), hp('b'))
	seqSet.Seq = 5
	stateNoHash := op("delete", hp('a'), nil)
	stateNoHash.AfterState = hp('x')
	globalDelete := Op{OpID: "o", Kind: "delete", ObjectType: "tempo", ObjectID: "tempo", BeforeHash: hp('a')}
	editRev := op("edit", hp('a'), hp('b'))
	editRev.RevertsOpID = &rev
	badHash := "ABC"
	invalid := map[string]*OpSubmit{
		"no tx":            {Ops: []Op{op("create", nil, hp('a'))}},
		"no ops":           {TxID: "t"},
		"too many":         {TxID: "t", Ops: make([]Op, 11)},
		"create w/ before": {TxID: "t", Ops: []Op{op("create", hp('a'), hp('b'))}},
		"edit w/o before":  {TxID: "t", Ops: []Op{op("edit", nil, hp('b'))}},
		"undo w/o revert":  {TxID: "t", Ops: []Op{op("undo", hp('a'), hp('b'))}},
		"revert on edit":   {TxID: "t", Ops: []Op{editRev}},
		"seq set":          {TxID: "t", Ops: []Op{seqSet}},
		"state w/o hash":   {TxID: "t", Ops: []Op{stateNoHash}},
		"global delete":    {TxID: "t", Ops: []Op{globalDelete}},
		"bad hash":         {TxID: "t", Ops: []Op{op("edit", &badHash, hp('b'))}},
		"unknown kind":     {TxID: "t", Ops: []Op{op("merge", hp('a'), hp('b'))}},
		"same object 2x":   {TxID: "t", Ops: []Op{op("edit", hp('a'), hp('b')), {OpID: "o2", Kind: "edit", ObjectType: "track", ObjectID: guid, BeforeHash: hp('b'), AfterHash: hp('c')}}},
	}
	for name, m := range invalid {
		if ValidateSubmit(m, 10) == nil {
			t.Errorf("%s: accepted", name)
		}
	}
}
