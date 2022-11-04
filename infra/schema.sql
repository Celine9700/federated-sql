-- Load one dataset on one source. Pass source_id, manifest_sha and reader through psql.
\set ON_ERROR_STOP on
BEGIN;
REVOKE ALL ON SCHEMA public FROM PUBLIC;
CREATE TABLE trades (
  source_id     smallint    NOT NULL CHECK (source_id = :source_id),
  trade_id      bigint      NOT NULL,
  venue         text        NOT NULL CHECK (venue <> ''),
  traded_at     timestamptz NOT NULL,
  instrument_id text,
  value_cents   bigint      NOT NULL CHECK (value_cents > 0),
  fee_cents     bigint      NOT NULL CHECK (fee_cents > 0),
  PRIMARY KEY (source_id, trade_id)
);
-- The coordinator checks this row to make sure it opened the right dataset.
CREATE TABLE dataset_meta (
  manifest_sha256 text NOT NULL, schema_version int NOT NULL, source_id smallint NOT NULL, row_count bigint NOT NULL
);
\copy trades FROM pstdin WITH (FORMAT csv, HEADER true)
CREATE INDEX trades_traded_at ON trades (traded_at);
INSERT INTO dataset_meta SELECT :'manifest_sha', 1, :source_id, count(*) FROM trades;
GRANT USAGE ON SCHEMA public TO :"reader";
GRANT SELECT ON trades, dataset_meta TO :"reader";
COMMIT;
VACUUM (ANALYZE) trades;
