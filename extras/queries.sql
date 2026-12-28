-- Optional interactive queries for the SQLite command-line shell.
-- Run with sqlite3 -readonly "$HOME/.cache/flashdu/index.db" < extras/queries.sql
-- Queries use one consistent read snapshot. They do no filesystem traversal.
.bail on
.headers on
.mode json
PRAGMA query_only=ON;
BEGIN;

-- Current coverage and generation. See README.md for state definitions.
SELECT k,v FROM meta WHERE k IN ('state','root','generation','updated','errors','overflows');

-- Find the 20 largest individual regular file entries by allocated bytes.
-- Paths are assembled only for the winners and their ancestors.
-- A hard-linked file can have more than one matching name.
WITH RECURSIVE
big AS (
  SELECT id, parent, name, alloc, size FROM nodes
  WHERE kind=0 ORDER BY alloc DESC, id LIMIT 20
),
up(id,parent,suffix,allocated,apparent) AS (
  SELECT id,parent,name,alloc,size FROM big
  UNION ALL
  SELECT up.id,n.parent,n.name||'/'||up.suffix,up.allocated,up.apparent
  FROM up JOIN nodes n ON n.id=up.parent WHERE up.parent<>1
)
SELECT rtrim((SELECT v FROM meta WHERE k='root'),'/')||'/'||suffix AS path,
       allocated,apparent
FROM up WHERE parent=1 ORDER BY allocated DESC,id;

-- Root children with multiple directory entries naming the same inode.
-- An alias elsewhere under the root counts, even under another directory.
SELECT a.name AS root_entry, a.ino, a.alloc AS allocated,
       (SELECT count(*) FROM nodes b WHERE b.ino=a.ino AND b.kind<>1) AS names
FROM nodes a WHERE a.parent=1 AND a.kind<>1
 AND EXISTS(SELECT 1 FROM nodes b WHERE b.ino=a.ino AND b.kind<>1 AND b.id<>a.id)
ORDER BY a.alloc DESC LIMIT 20;

COMMIT;
