"""Settings for capturing the SQL of Django's test suite (roadmap M6-1).

Django's own SQLite test settings (tests/test_sqlite.py of Django 5.2), on
the stock SQLite backend, with the capturing runner. See README.md.
"""

DATABASES = {
    "default": {"ENGINE": "django.db.backends.sqlite3"},
    "other": {"ENGINE": "django.db.backends.sqlite3"},
}
SECRET_KEY = "django_tests_secret_key"
PASSWORD_HASHERS = ["django.contrib.auth.hashers.MD5PasswordHasher"]
DEFAULT_AUTO_FIELD = "django.db.models.AutoField"
USE_TZ = False
TEST_RUNNER = "capture_runner.CaptureRunner"
