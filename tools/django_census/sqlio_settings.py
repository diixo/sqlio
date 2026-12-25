"""Settings for running Django's test suite on sqlio_django itself (roadmap
M6-1): its failures should be the census's. The test databases are Django's
default, named shared in-memory ones (M6-2c).
"""

import os
import tempfile

_DIR = os.environ.get("SQLIO_DJANGO_TEST_DIR") or tempfile.mkdtemp(prefix="sqlio_django_tests_")

DATABASES = {
    "default": {"ENGINE": "sqlio_django", "NAME": os.path.join(_DIR, "default.db")},
    "other": {"ENGINE": "sqlio_django", "NAME": os.path.join(_DIR, "other.db")},
}
SECRET_KEY = "django_tests_secret_key"
PASSWORD_HASHERS = ["django.contrib.auth.hashers.MD5PasswordHasher"]
DEFAULT_AUTO_FIELD = "django.db.models.AutoField"
USE_TZ = False
