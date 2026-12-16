package session

import (
	"sort"
	"time"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

// pluginRequest is an open plugin request (ARCHITECTURE.md §12.3): From asked
// To for a plugin. Hash is set once To offered a package.
type pluginRequest struct {
	from, to string
	hash     string
	expires  time.Time
}

func (s *Session) manifestsLocked() []protocol.UserManifest {
	out := make([]protocol.UserManifest, 0, len(s.manifests))
	for _, m := range s.manifests {
		out = append(out, *m)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].UserID < out[j].UserID })
	return out
}

// onlineLocked returns the connected client of a user (nil when offline or unknown).
func (s *Session) onlineLocked(userID string) *Client {
	if mem, ok := s.members[userID]; ok {
		return mem.client
	}
	return nil
}

func (s *Session) pluginManifest(c *Client, m *protocol.PluginManifest) {
	if err := m.Validate(); err != nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, err.Error()))
		return
	}
	um := m.UserManifest
	um.UserID = c.UserID
	if um.Plugins == nil {
		um.Plugins = []protocol.PluginEntry{}
	}
	s.manifests[c.UserID] = &um
	s.broadcastLocked(c, protocol.PluginManifest{Envelope: env(protocol.TypePluginManifest, ""), UserManifest: um})
}

func (s *Session) pluginRequest(c *Client, m *protocol.PluginRequest) {
	switch {
	case !protocol.ValidRequestID(m.RequestID):
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, "invalid request_id"))
		return
	case m.To == c.UserID:
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, "cannot request a plugin from yourself"))
		return
	case s.requests[m.RequestID] != nil:
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, "request_id is in use"))
		return
	}
	if err := m.Plugin.Validate(); err != nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, err.Error()))
		return
	}
	open := 0
	for _, r := range s.requests {
		if r.from == c.UserID {
			open++
		}
	}
	if open >= s.m.opts.MaxPluginRequests {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, "too many open plugin requests"))
		return
	}
	to := s.onlineLocked(m.To)
	if to == nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrNotFound, "that user is not online"))
		return
	}
	s.requests[m.RequestID] = &pluginRequest{from: c.UserID, to: m.To, expires: s.m.opts.Now().Add(s.m.opts.PluginTTL)}
	s.sendLocked(to, protocol.PluginRequest{Envelope: env(protocol.TypePluginRequest, ""), RequestID: m.RequestID, From: c.UserID, Plugin: m.Plugin})
}

func (s *Session) pluginOffer(c *Client, m *protocol.PluginOffer) {
	r := s.requests[m.RequestID]
	if r == nil || r.to != c.UserID {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrNotFound, "no such plugin request"))
		return
	}
	if err := m.Package.Validate(); err != nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, err.Error()))
		return
	}
	if s.m.opts.Packages == nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrNotImplemented, "this server does not store plugin packages"))
		return
	}
	if !s.m.opts.Packages.Has(s.name, m.Package.Hash) {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrBadRequest, "upload the package first (PUT /packages/{hash})"))
		return
	}
	if r.hash != "" && r.hash != m.Package.Hash {
		s.deletePackageLocked(r.hash, m.RequestID)
	}
	r.hash = m.Package.Hash
	r.expires = s.m.opts.Now().Add(s.m.opts.PluginTTL)
	from := s.onlineLocked(r.from)
	if from == nil {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrNotFound, "the requester is not online"))
		return
	}
	s.sendLocked(from, protocol.PluginOffer{Envelope: env(protocol.TypePluginOffer, ""), RequestID: m.RequestID, From: c.UserID, Package: m.Package})
}

func (s *Session) pluginDecline(c *Client, m *protocol.PluginDecline) {
	r := s.requests[m.RequestID]
	if r == nil || (r.to != c.UserID && r.from != c.UserID) {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrNotFound, "no such plugin request"))
		return
	}
	other := r.from
	if c.UserID == r.from {
		other = r.to
	}
	s.dropRequestLocked(m.RequestID)
	if oc := s.onlineLocked(other); oc != nil {
		reason := m.Reason
		if len(reason) > protocol.MaxPluginField {
			reason = reason[:protocol.MaxPluginField]
		}
		s.sendLocked(oc, protocol.PluginDecline{Envelope: env(protocol.TypePluginDecline, ""), RequestID: m.RequestID, From: c.UserID, Reason: reason})
	}
}

func (s *Session) pluginReceived(c *Client, m *protocol.PluginReceived) {
	r := s.requests[m.RequestID]
	if r == nil || r.from != c.UserID {
		s.sendLocked(c, errMsg(m.ID, protocol.ErrNotFound, "no such plugin request"))
		return
	}
	owner := r.to
	s.dropRequestLocked(m.RequestID)
	if oc := s.onlineLocked(owner); oc != nil {
		s.sendLocked(oc, protocol.PluginReceived{Envelope: env(protocol.TypePluginReceived, ""), RequestID: m.RequestID, From: c.UserID})
	}
}

// dropRequestLocked forgets a request and deletes its package (unless another request offers the same one).
func (s *Session) dropRequestLocked(id string) {
	r := s.requests[id]
	if r == nil {
		return
	}
	delete(s.requests, id)
	if r.hash != "" {
		s.deletePackageLocked(r.hash, id)
	}
}

func (s *Session) deletePackageLocked(hash, exceptRequest string) {
	for id, o := range s.requests {
		if id != exceptRequest && o.hash == hash {
			return
		}
	}
	if s.m.opts.Packages == nil {
		return
	}
	if err := s.m.opts.Packages.Delete(s.name, hash); err != nil {
		s.m.log.Warn("deleting plugin package failed", "session", s.name, "hash", hash, "err", err)
	}
}
