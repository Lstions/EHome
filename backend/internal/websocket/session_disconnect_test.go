package websocket

import (
	"testing"
	"time"

	authservice "ehome/backend/internal/auth"
	"ehome/backend/internal/models"
	"ehome/backend/testutil"
)

func TestHubDisconnectSessionClosesOnlyMatchingSession(t *testing.T) {
	hub := NewHub()
	first := &Client{SubjectID: 1, SessionID: "sid-a", send: make(chan []byte, 1)}
	second := &Client{SubjectID: 1, SessionID: "sid-b", send: make(chan []byte, 1)}
	third := &Client{SubjectID: 2, SessionID: "sid-c", send: make(chan []byte, 1)}
	for _, c := range []*Client{first, second, third} {
		hub.clients[c] = true
	}

	if count := hub.DisconnectSession(""); count != 0 {
		t.Fatalf("empty session id disconnected=%d", count)
	}
	if count := hub.DisconnectSession("sid-missing"); count != 0 {
		t.Fatalf("unknown session id disconnected=%d", count)
	}
	if count := hub.DisconnectSession("sid-a"); count != 1 {
		t.Fatalf("disconnect session sid-a=%d want 1", count)
	}
	if _, ok := hub.clients[first]; ok {
		t.Fatal("matching session remains registered")
	}
	select {
	case _, ok := <-first.send:
		if ok {
			t.Fatal("matching session send channel is still open")
		}
	case <-time.After(time.Second):
		t.Fatal("matching session channel was not closed")
	}
	if _, ok := hub.clients[second]; !ok {
		t.Fatal("same-subject other session was disconnected")
	}
	if _, ok := hub.clients[third]; !ok {
		t.Fatal("other-subject session was disconnected")
	}
	if count := hub.DisconnectSession("sid-a"); count != 0 {
		t.Fatalf("already disconnected session count=%d", count)
	}
}

func TestClientSessionValidUsesAuthoritativeSessionValidator(t *testing.T) {
	db := testutil.OpenTestDB(t)
	now := time.Now().UTC()
	if err := db.Create(&models.AuthState{Key: models.SystemAuthStateKey, State: models.AuthStateInitialized, SecurityVersion: 1, InitializedAt: &now}).Error; err != nil {
		t.Fatal(err)
	}
	subjectKey := models.SystemAdminSubjectKey
	user := models.User{Username: "admin", PasswordHash: "hash", Role: "admin", Enabled: true, SubjectKey: &subjectKey, SessionVersion: 1, InitializedAt: &now}
	if err := db.Create(&user).Error; err != nil {
		t.Fatal(err)
	}

	secret := []byte("ws-session-validator-secret-32-bytes")
	svc := authservice.NewSessionService(db, secret)
	token, sess, err := svc.Issue(user, authservice.SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	claims, err := authservice.ParseSessionToken(token, secret, time.Now())
	if err != nil {
		t.Fatal(err)
	}

	hub := NewHub()
	hub.SetSessionValidator(svc.ValidateSessionID)
	client := &Client{hub: hub, SubjectID: user.ID, SessionID: sess.ID, SessionVersion: user.SessionVersion, ExpiresAt: claims.ExpiresAt.Time}
	if !client.SessionValid() {
		t.Fatal("valid session rejected by validator")
	}

	// Session id is required for a WebSocket client.
	noSID := *client
	noSID.SessionID = ""
	if noSID.SessionValid() {
		t.Fatal("client without session id accepted")
	}

	// Expired token expiry is rejected even while the DB row lives.
	expired := *client
	expired.ExpiresAt = time.Now().Add(-time.Second)
	if expired.SessionValid() {
		t.Fatal("expired token accepted")
	}

	// Revoking the session row invalidates SessionValid.
	if err := svc.Revoke(user.ID, sess.ID, "logout"); err != nil {
		t.Fatal(err)
	}
	if client.SessionValid() {
		t.Fatal("revoked session accepted")
	}

	// Session version bump invalidates even an unrevoked row.
	token2, sess2, err := svc.Issue(user, authservice.SessionCreateOptions{Kind: models.SessionKindStandard, LoginMethod: "password"})
	if err != nil {
		t.Fatal(err)
	}
	claims2, err := authservice.ParseSessionToken(token2, secret, time.Now())
	if err != nil {
		t.Fatal(err)
	}
	client2 := &Client{hub: hub, SubjectID: user.ID, SessionID: sess2.ID, SessionVersion: user.SessionVersion, ExpiresAt: claims2.ExpiresAt.Time}
	if !client2.SessionValid() {
		t.Fatal("second valid session rejected")
	}
	if err := db.Model(&models.User{}).Where("id = ?", user.ID).UpdateColumn("session_version", user.SessionVersion+1).Error; err != nil {
		t.Fatal(err)
	}
	if client2.SessionValid() {
		t.Fatal("session accepted after session version bump")
	}
}
