# The Django census (roadmap M6-1)

Which SQL Django 5.2 needs that sqlio refuses, ranked by how many of
Django's tests it blocks. The result is [`docs/django/census.md`](../../docs/django/census.md);
it orders the M6 tasks (roadmap, M6).

Running Django's suite on `sqlio_django` itself would not measure this:
Django creates the test databases by migrating every app before any test,
and those migrations need constraints sqlio refuses, so every test would
fail at the same first statement. So the census runs in two steps:

1. **Capture** (`capture_settings.py`, `capture_runner.py`): Django's own
   test suite runs on the stock SQLite backend, and every statement it
   executes through Django's SQLite cursor, and the parameter quoting it runs
   on the raw connection when it logs a query (`SELECT QUOTE(?), ...`), is
   recorded with the test that ran it (a test's own set-up included), the
   class set-up (`setUpClass`, `setUpTestData`), or `<setup>` for the test
   databases' creation, grouped by a normalized form.
2. **Classify** (`classify.py`): each group's sample is given to sqlio
   (CREATE TABLE executed as written; everything else prepared, not
   executed, against a constraint-free copy of every table the suite
   created); the first thing sqlio refuses is the statement's blocker.

## Running it

In an environment with this checkout's `sqlio` (`pip install .`), the
Django of the source tree whose tests run (`pip install django==5.2.20`, or
the sdist itself), Django's test requirements, and that source tree (its
sdist has the `tests/` directory):

```
cd django-5.2.20/tests
SQLIO_CENSUS_OUT=capture.json PYTHONPATH=<checkout>/tools/django_census \
    python runtests.py --settings=capture_settings --parallel 1
python <checkout>/tools/django_census/classify.py capture.json census.md
```

The capture leaves out what Django runs on the raw connection other than
the parameter quoting: the PRAGMAs at connect and `sqlite_compileoption_used`
when its functions are registered, which the backend needs anyway
(ADR-0012); and test apps that skip themselves for missing optional
dependencies.

`sqlio_settings.py` runs the suite on `sqlio_django` itself, with Django's
default test databases, named shared in-memory ones since M6-2c
(`--settings=sqlio_settings --parallel 1`): until the set-up
blockers are gone it stops while creating the test databases, at the
census's first set-up blocker.
