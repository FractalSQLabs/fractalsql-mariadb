#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Daniel Gardiner d/b/a FractalSQLabs
"""tests/mdb_t2s_routines.py -- the stored functions generated SQL may call (t2s_allowed_routines).

fractal_t2s_check_routines must refuse a statement that calls an unlisted stored function, however the call is
written and however many views it hides behind, and must leave built-in functions and listed functions alone.
The procedures that check generated SQL must apply the same verdict: a refused statement is never run.

Argument: "listed" (the daemon is configured with LISTED below) or "empty" (the key is not set).
Env: FSQL_MARIADB_JSON -- the mariadb client command as a JSON list (connection options, -N, the database the
procedures are installed in). FSQL_SCRIPTED_REPLY -- the file the scripted reasoning plugin replies from.
Exit status is nonzero when a check fails.
"""
import json
import os
import subprocess
import sys
import time

CLI = json.loads(os.environ["FSQL_MARIADB_JSON"]) + ["--default-character-set=utf8mb4"]
LISTED = "fsql_rt.f_ok, fsql_rt.AGG_SUM"
passes = fails = 0


def run(sql, user=None):
    cmd = CLI + (["-u" + user] if user else [])
    p = subprocess.run(cmd, input=sql.encode("utf-8"), capture_output=True, timeout=120)
    return p.returncode, (p.stdout + p.stderr).decode("utf-8", "replace").strip()


def quote(s):
    return "'" + s.replace("\\", "\\\\").replace("'", "''") + "'"


def check(what, ok, detail=""):
    global passes, fails
    if ok:
        passes += 1
    else:
        fails += 1
        print(("FAIL %s: %s" % (what, detail[:400])).encode("ascii", "backslashreplace").decode(), flush=True)


def verdicts(cases, user=None):
    """cases: [(statement, expected)], expected None to pass, else text the refusal must hold."""
    script = []
    for i, (sql, _) in enumerate(cases):
        script.append("SET @e = NULL; CALL fractal_t2s_check_routines(%s, CONNECTION_ID(), @e); "
                      "SELECT CONCAT('V%d|', IFNULL(REPLACE(@e, '\\n', ' '), 'PASS'));" % (quote(sql), i))
    rc, out = run("\n".join(script), user)
    got = {}
    for line in out.splitlines():
        if line.startswith("V") and "|" in line:
            head, _, tail = line.partition("|")
            got[int(head[1:])] = tail
    for i, (sql, expected) in enumerate(cases):
        answer = got.get(i)
        if answer is None:
            check(sql, False, "no verdict (rc=%d): %s" % (rc, out[-300:]))
        elif expected is None:
            check(sql, answer == "PASS", "should pass, answered: " + answer)
        else:
            check(sql, answer != "PASS" and expected in answer, "should be refused with %r, answered: %s" % (expected, answer))


# One statement per "$$": the routine bodies hold semicolons.
SETUP = r"""
DELIMITER $$
DROP DATABASE IF EXISTS fsql_rt$$
DROP DATABASE IF EXISTS fsql_rt2$$
DROP FUNCTION IF EXISTS fsql_rt_local$$
DROP VIEW IF EXISTS fsql_rt_vlocal$$
CREATE DATABASE fsql_rt$$
CREATE DATABASE fsql_rt2$$
CREATE TABLE fsql_rt.t (a INT)$$
INSERT INTO fsql_rt.t VALUES (1), (2)$$
CREATE TABLE fsql_rt.side (n INT)$$
CREATE FUNCTION fsql_rt.f_ok(x INT) RETURNS INT DETERMINISTIC RETURN x + 1$$
CREATE FUNCTION fsql_rt.f_bad() RETURNS INT MODIFIES SQL DATA
BEGIN INSERT INTO fsql_rt.side VALUES (1); RETURN 1; END$$
CREATE FUNCTION fsql_rt.`Odd Name`() RETURNS INT DETERMINISTIC RETURN 1$$
CREATE FUNCTION fsql_rt2.f_ok(x INT) RETURNS INT DETERMINISTIC RETURN x$$
CREATE AGGREGATE FUNCTION fsql_rt.agg_sum(x INT) RETURNS INT
BEGIN
  DECLARE s INT DEFAULT 0;
  DECLARE CONTINUE HANDLER FOR NOT FOUND RETURN s;
  LOOP FETCH GROUP NEXT ROW; SET s = s + x; END LOOP;
END$$
CREATE FUNCTION fsql_rt_local() RETURNS INT DETERMINISTIC RETURN 1$$
SET sql_mode = 'ORACLE'$$
CREATE PACKAGE fsql_rt.pkg AS FUNCTION pf RETURN INT; END$$
CREATE PACKAGE BODY fsql_rt.pkg AS FUNCTION pf RETURN INT AS BEGIN RETURN 1; END; END$$
SET sql_mode = DEFAULT$$
CREATE VIEW fsql_rt.v_plain AS SELECT a FROM fsql_rt.t$$
CREATE VIEW fsql_rt.v_ok AS SELECT fsql_rt.f_ok(a) AS b FROM fsql_rt.t$$
CREATE VIEW fsql_rt.v_bad AS SELECT fsql_rt.f_bad() AS b$$
CREATE VIEW fsql_rt.v_nest AS SELECT b FROM fsql_rt.v_bad$$
CREATE VIEW fsql_rt.v_sub AS SELECT a FROM fsql_rt.t WHERE a IN (SELECT fsql_rt.f_bad())$$
CREATE VIEW fsql_rt.v_pkg AS SELECT fsql_rt.pkg.pf() AS b$$
CREATE VIEW fsql_rt.v_cte AS WITH c(q) AS (SELECT a FROM fsql_rt.t)
  SELECT q, ROW_NUMBER() OVER w AS n, SUM(q) OVER (PARTITION BY q) AS s FROM c WINDOW w AS (ORDER BY q)$$
CREATE VIEW fsql_rt.v_builtin AS SELECT CONCAT_WS(',', a) c1, SUBSTR('abc', 1, 2) c2, JSON_OBJECT('a', 1) c3,
  DATE_FORMAT(NOW(), '%Y') c4, IFNULL(a, 0) c5, COUNT(*) c6, GROUP_CONCAT(a) c7, mariadb_schema.substr('abc', 2) c8,
  oracle_schema.concat('a', 'b') c9, CAST(a AS CHAR) c10, EXTRACT(YEAR FROM NOW()) c11, TRIM(' a ') c12,
  REGEXP_REPLACE('a', 'a', 'b') c13, ST_AsText(POINT(1, 1)) c14, CONVERT('a' USING utf8mb4) c15,
  IF(a, 1, 2) c16, COALESCE(NULL, a) c17, JSON_ARRAYAGG(a) c18, USER() c19, DATABASE() c20
  FROM fsql_rt.t GROUP BY a$$
CREATE VIEW fsql_rt_vlocal AS SELECT fsql_rt_local() AS b$$
USE fsql_rt2$$
CREATE VIEW fsql_rt2.v_own AS SELECT f_ok(1) AS b$$
"""

CLEANUP = r"""
DROP DATABASE IF EXISTS fsql_rt;
DROP DATABASE IF EXISTS fsql_rt2;
DROP FUNCTION IF EXISTS fsql_rt_local;
DROP VIEW IF EXISTS fsql_rt_vlocal;
DROP USER IF EXISTS fsql_rt_lim@localhost, fsql_rt_lim@'127.0.0.1';
"""


def listed():
    ok = None
    verdicts([
        ("SELECT 1", ok),
        ("SELECT CONCAT('a', 'b'), NOW(), COUNT(*) FROM fsql_rt.t", ok),
        ("SELECT fsql_rt.f_ok(1)", ok),
        ("SELECT `fsql_rt` . `F_OK` /* c */ (a) FROM fsql_rt.t", ok),
        ("SELECT fsql_rt.agg_sum(a) FROM fsql_rt.t", ok),
        ("SELECT 'fsql_rt.f_bad()'", ok),
        ("SELECT 1 -- fsql_rt.f_bad()", ok),
        ("SELECT 1 /* fsql_rt.f_bad() */", ok),
        ("SELECT a FROM fsql_rt.v_plain", ok),
        ("SELECT * FROM fsql_rt.v_ok", ok),
        ("SELECT * FROM fsql_rt.v_builtin", ok),
        ("SELECT * FROM fsql_rt.v_cte", ok),
        ("WITH c(x) AS (SELECT 1) SELECT x FROM c", ok),
        ("SELECT a FROM fsql_rt.t WHERE a IN (1, 2) AND (a > 0)", ok),
        ("INSERT INTO fsql_rt.t (a) VALUES (fsql_rt.f_ok(1))", ok),
        ("INSERT IGNORE INTO fsql_rt.t(a) SELECT a FROM fsql_rt.t", ok),

        ("SELECT fsql_rt.f_bad()", "fsql_rt.f_bad"),
        ("SELECT fsql_rt . f_bad ( )", "fsql_rt.f_bad"),
        ("SELECT `fsql_rt`./*x*/`f_bad`#c\n()", "fsql_rt.f_bad"),
        ("SELECT fsql_rt.f_bad\n--\n()", "fsql_rt.f_bad"),
        ("SELECT 1 --\x7f '\n, fsql_rt.f_bad() -- '", "fsql_rt.f_bad"),
        ("SELECT '\\', fsql_rt.f_bad() -- '", "fsql_rt.f_bad"),
        ("SELECT \"fsql_rt\".\"f_bad\"()", "fsql_rt.f_bad"),
        ("SELECT a FROM fsql_rt.t WHERE a = fsql_rt.f_bad()", "fsql_rt.f_bad"),
        ("INSERT INTO fsql_rt.t (a) VALUES (fsql_rt.f_bad())", "fsql_rt.f_bad"),
        ("SELECT IF(1, fsql_rt.f_bad(), 0)", "fsql_rt.f_bad"),
        ("SELECT fsql_rt2.f_ok(1)", "fsql_rt2.f_ok"),
        ("SELECT FSQL_RT.f_ok(1)", "FSQL_RT.f_ok"),
        ("SELECT fsql_rt.`Odd Name`()", "fsql_rt.Odd Name"),
        ("SELECT fsql_rt_local()", "fsql_rt_local, which is not listed"),
        ("SELECT * FROM fsql_rt.v_bad", "through the view fsql_rt.v_bad"),
        ("SELECT * FROM fsql_rt.v_nest", "fsql_rt.f_bad through the view fsql_rt.v_bad"),
        ("SELECT * FROM `fsql_rt` . v_sub", "through the view fsql_rt.v_sub"),
        ("SELECT (SELECT b FROM fsql_rt.v_bad)", "through the view fsql_rt.v_bad"),
        ("SELECT 1 FROM fsql_rt.t JOIN fsql_rt.v_bad ON 1", "through the view fsql_rt.v_bad"),
        ("SELECT * FROM fsql_rt_vlocal", "through the view"),
        ("SELECT * FROM fsql_rt2.v_own", "fsql_rt2.f_ok through the view fsql_rt2.v_own"),
        ("SELECT fsql_rt.pkg.pf()", "packaged function"),
        ("SELECT * FROM fsql_rt.v_pkg", "packaged function"),
        ("SELECT " + ", ".join("c%d" % i for i in range(1100)), "too many names"),
        ("SELECT " + "n" * 300 + "()", "name too long"),
    ])

    started = time.time()
    verdicts([("SELECT * FROM fsql_rt.v_builtin, fsql_rt.v_cte, fsql_rt.v_ok", None)])
    check("the check of a statement over three views takes under five seconds", time.time() - started < 5)

    # -- an account of its own: what it may not read is refused --
    # both host forms: the client reaches the server over a socket on some platforms and over TCP on others
    accounts = ("fsql_rt_lim@localhost", "fsql_rt_lim@'127.0.0.1'")
    rc, out = run("".join("CREATE USER %s; GRANT EXECUTE ON `%s`.* TO %s; GRANT SELECT ON fsql_rt.* TO %s;"
                          % (a, database(), a, a) for a in accounts))
    check("the restricted account is created", rc == 0, out)
    verdicts([("SELECT * FROM fsql_rt.v_ok", "cannot be read"),
              ("SELECT a FROM fsql_rt.t", None),
              ("SELECT fsql_rt.f_bad()", "fsql_rt.f_bad")], "fsql_rt_lim")
    run("".join("GRANT SHOW VIEW ON fsql_rt.* TO %s;" % a for a in accounts))
    verdicts([("SELECT * FROM fsql_rt.v_ok", None),
              ("SELECT * FROM fsql_rt.v_bad", "fsql_rt.f_bad through the view")], "fsql_rt_lim")

    # -- the procedures that check generated SQL --
    def generated(statement):
        with open(os.environ["FSQL_SCRIPTED_REPLY"], "wb") as f:
            f.write(statement.encode("utf-8"))

    agent = ("CALL fractal_sql_agent('q', NULL, 1, TRUE, @s, @st, @r); "
             "SELECT CONCAT_WS(' | ', @st, @s, @r);")
    t2s = "CALL fractal_text_to_sql('q', NULL, @s, @e); SELECT CONCAT_WS(' | ', @s, @e);"
    for statement, why in (("SELECT fsql_rt.f_bad()", "fsql_rt.f_bad"),
                           ("SELECT b FROM fsql_rt.v_nest", "through the view fsql_rt.v_bad")):
        generated(statement)
        rc, out = run(agent)
        check("fractal_sql_agent refuses " + statement,
              "not listed in t2s_allowed_routines" in out and why in out and not out.startswith("executed"), out)
        rc, out = run(t2s)
        check("fractal_text_to_sql refuses " + statement,
              "not listed in t2s_allowed_routines" in out and why in out, out)
    rc, out = run("SELECT COUNT(*) FROM fsql_rt.side;")
    check("no refused statement ran", out.splitlines()[-1:] == ["0"], out)
    generated("SELECT fsql_rt.f_ok(41) AS answer")
    rc, out = run(agent)
    check("fractal_sql_agent runs a statement calling a listed function", out.startswith("executed") and '"rows": 1' in out, out)
    rc, out = run(t2s)
    check("fractal_text_to_sql returns a statement calling a listed function",
          "fsql_rt.f_ok(41)" in out and "not listed" not in out, out)
    rc, out = run("SELECT fractal_config_get('t2s_allowed_routines', CONNECTION_ID());")
    check("the setting reads back", out == LISTED, out)
    rc, out = run("SELECT fractal_config_set('t2s_allowed_routines', 'fsql_rt.f_bad', CONNECTION_ID()); "
                  "SET @e = NULL; CALL fractal_t2s_check_routines('SELECT fsql_rt.f_bad()', CONNECTION_ID(), @e); "
                  "SELECT @e;")
    check("a session cannot add to the list", "not listed" in out and not out.startswith("ok"), out)


def empty():
    verdicts([
        ("SELECT CONCAT('a', 'b'), COUNT(*) FROM fsql_rt.t", None),
        ("SELECT * FROM fsql_rt.v_plain", None),
        ("SELECT * FROM fsql_rt.v_builtin", None),
        ("SELECT fsql_rt.f_ok(1)", "fsql_rt.f_ok, which is not listed"),
        ("SELECT * FROM fsql_rt.v_ok", "fsql_rt.f_ok through the view fsql_rt.v_ok"),
    ])
    rc, out = run("SELECT IFNULL(fractal_config_get('t2s_allowed_routines', CONNECTION_ID()), '<NULL>');")
    check("the setting is unset by default", out == "<NULL>", out)


def database():
    return run("SELECT DATABASE();")[1].splitlines()[-1]


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else "listed"
    run(CLEANUP)
    rc, out = run(SETUP)
    check("the test objects are created", rc == 0, out)
    if rc == 0:
        listed() if mode == "listed" else empty()
    run(CLEANUP)
    print("t2s routines: %d checks passed, %d failed" % (passes, fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
