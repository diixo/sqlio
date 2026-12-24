"""Settings for running Django's test suite on sqlio_django itself (roadmap
M6-1): its failures should be the census's. The test databases are files,
as the named shared in-memory databases Django uses by default come in M6-2.
"""

import os
import tempfile

_DIR = os.environ.get("SQLIO_DJANGO_TEST_DIR") or tempfile.mkdtemp(prefix="sqlio_django_tests_")

DATABASES = {
    "default": {"ENGINE": "sqlio_django", "NAME": os.path.join(_DIR, "default.db"),
                "TEST": {"NAME": os.path.join(_DIR, "test_default.db")}},
    "other": {"ENGINE": "sqlio_django", "NAME": os.path.join(_DIR, "other.db"),
              "TEST": {"NAME": os.path.join(_DIR, "test_other.db")}},
}
SECRET_KEY = "django_tests_secret_key"
PASSWORD_HASHERS = ["django.contrib.auth.hashers.MD5PasswordHasher"]
DEFAULT_AUTO_FIELD = "django.db.models.AutoField"
USE_TZ = False
