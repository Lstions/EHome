package auth

import (
	"errors"
	"strings"
	"testing"
)

func TestValidatePasswordLengthBoundaries(t *testing.T) {
	cases := []struct {
		name     string
		password string
		wantErr  error
	}{
		{"empty", "", ErrPasswordTooShort},
		{"11 bytes", strings.Repeat("a", 11), ErrPasswordTooShort},
		{"12 bytes lower bound", strings.Repeat("a", 12), nil},
		{"32 bytes", strings.Repeat("b", 32), nil},
		{"72 bytes upper bound", strings.Repeat("c", 72), nil},
		{"73 bytes over bcrypt limit", strings.Repeat("d", 73), ErrPasswordTooLong},
		{"multibyte 9 bytes too short", "密码密", ErrPasswordTooShort},
		{"multibyte 12 bytes accepted", "密码密码", nil},
		{"multibyte 72 bytes accepted", strings.Repeat("密", 24), nil},
		{"multibyte 73 bytes too long", strings.Repeat("密", 24) + "a", ErrPasswordTooLong},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			err := ValidatePassword("admin", tc.password)
			if !errors.Is(err, tc.wantErr) {
				t.Fatalf("ValidatePassword len=%d err=%v want %v", len(tc.password), err, tc.wantErr)
			}
		})
	}
}

func TestValidatePasswordRejectsUsernameCollision(t *testing.T) {
	cases := []struct {
		name     string
		username string
		password string
		wantErr  error
	}{
		{"exact match", "administrator", "administrator", ErrPasswordEqualsUser},
		{"case insensitive", "administrator", "Administrator", ErrPasswordEqualsUser},
		{"trimmed username", "  Administrator  ", "administrator", ErrPasswordEqualsUser},
		{"prefix only is fine", "administrator", "administrator!", nil},
		{"empty username disables check", "", "administrator", nil},
		{"unrelated password", "administrator", "some-other-secret", nil},
		{"different long username", "admin-1234567", "admin-12345678", nil},
		{"same long username", "admin-1234567", "ADMIN-1234567", ErrPasswordEqualsUser},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			err := ValidatePassword(tc.username, tc.password)
			if !errors.Is(err, tc.wantErr) {
				t.Fatalf("ValidatePassword(%q, len=%d) err=%v want %v", tc.username, len(tc.password), err, tc.wantErr)
			}
		})
	}
}

func TestValidateInitializationInputUsesPasswordPolicy(t *testing.T) {
	if err := validateInitializationInput("", "valid-password-123"); err == nil {
		t.Fatal("empty username accepted")
	}
	if err := validateInitializationInput("administrator", "administrator"); !errors.Is(err, ErrPasswordEqualsUser) {
		t.Fatalf("username collision: err=%v", err)
	}
	if err := validateInitializationInput("admin", "too-short"); !errors.Is(err, ErrPasswordTooShort) {
		t.Fatalf("short password: err=%v", err)
	}
	if err := validateInitializationInput("admin", strings.Repeat("x", 73)); !errors.Is(err, ErrPasswordTooLong) {
		t.Fatalf("long password: err=%v", err)
	}
	if err := validateInitializationInput("administrator", "some-valid-password"); err != nil {
		t.Fatalf("valid input rejected: %v", err)
	}
}
