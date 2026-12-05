-- The tables the bcp test files in this directory were exported from (SQL Server 2022), see README.md
SET NOCOUNT ON;
IF DB_ID('bcptest') IS NOT NULL DROP DATABASE bcptest;
GO
CREATE DATABASE bcptest COLLATE Japanese_CI_AS;
GO
USE bcptest;
GO
CREATE TABLE all_types (
  id int, b bit, ti tinyint, si smallint, bi bigint, r real, f float, d decimal(10,2), n numeric(38,10),
  m money, sm smallmoney, dt datetime, sdt smalldatetime, dd date, t time, t3 time(3), t0 time(0),
  dt2 datetime2, dt23 datetime2(3), dto datetimeoffset, dto3 datetimeoffset(3), g uniqueidentifier,
  c char(5), vc varchar(20), nc nchar(5), nvc nvarchar(20), bn binary(4), vb varbinary(10),
  vmax varchar(max), nvmax nvarchar(max), vbmax varbinary(max), x xml, tx text, ntx ntext, img image,
  sv sql_variant, rv rowversion
);
INSERT INTO all_types (id,b,ti,si,bi,r,f,d,n,m,sm,dt,sdt,dd,t,t3,t0,dt2,dt23,dto,dto3,g,c,vc,nc,nvc,bn,vb,vmax,nvmax,vbmax,x,tx,ntx,img,sv)
VALUES
(1, 1, 200, -12345, 9007199254740993, 1.5, 3.25, 12345678.91, -1234567890123456789012345678.0123456789,
 922337203685477.5807, -214748.3648, '2024-01-15T10:30:00.500', '2024-02-29T23:59:00', '2024-12-31',
 '13:45:30.1234567', '13:45:30.123', '13:45:30', '2001-02-03T04:05:06.7891234', '2001-02-03T04:05:06.789',
 '2024-06-01T12:00:00.1234567+09:00', '2024-06-01T12:00:00.123-05:00', '6F9619FF-8B86-D011-B42D-00C04FC964FF',
 'ab', 'hello', N'日本', N'こんにちは', 0xDEADBEEF, 0x0102, REPLICATE(CAST('x' AS varchar(max)), 9000),
 N'日本語テキスト 😀', 0xCAFE, N'<a>テスト</a>', 'text value', N'ntext 値', 0x00FF, CAST(CAST(42 AS int) AS sql_variant)),
(2, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
 NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL),
(3, 0, 0, 32767, -9223372036854775808, -0.25, -1e100, -0.05, 0, -1, 0.0001, '1753-01-01', '1900-01-01',
 '0001-01-01', '00:00:00', '23:59:59.999', '23:59:59', '9999-12-31T23:59:59.9999999', '0001-01-01',
 '2000-01-01T00:00:00-05:00', '2000-01-01T00:00:00+14:00', '00000000-0000-0000-0000-000000000000',
 '', '', N'', N'', 0x, 0x, '', N'', 0x, N'', '', N'', 0x, CAST(N'文字列' AS sql_variant));
CREATE TABLE not_null (id int NOT NULL, name varchar(10) NOT NULL, amount decimal(5,1) NOT NULL,
  ts datetime NOT NULL, flag bit NOT NULL, big bigint NOT NULL, price money NOT NULL, ratio float NOT NULL,
  small smallint NOT NULL, d date NOT NULL, g uniqueidentifier NOT NULL, nm nvarchar(10) NOT NULL);
INSERT INTO not_null VALUES
(1, 'a', 1.5, '1900-01-01', 1, 10, 12.34, 0.5, 7, '2024-01-01', NEWID(), N'東京'),
(2, 'bb', -2.5, '1753-01-01T12:00:00', 0, 20000000000, -99.99, 1e10, -7, '1999-12-31', NEWID(), N'大阪'),
(3, 'ccc', 9999.9, '2020-05-17T08:15:30', 1, -1, 0, -3.5, 0, '2000-02-29', NEWID(), N'');
CREATE TABLE jp (id int NOT NULL, name varchar(20), memo nvarchar(20));
INSERT INTO jp VALUES (1, 'テスト', N'メモ'), (2, NULL, N'abc'), (3, 'ｶﾅ漢字', NULL);
GO

IF OBJECT_ID('orders') IS NOT NULL DROP TABLE orders;
CREATE TABLE orders (order_id int NOT NULL, customer nvarchar(50) NOT NULL, amount decimal(12,2) NOT NULL,
  ordered_at datetime NOT NULL, shipped bit NULL, qty smallint NOT NULL, note varchar(100) NULL, price money NOT NULL);
INSERT INTO orders SELECT value, N'顧客' + CAST(value % 97 AS nvarchar(10)), (value * 37 % 100000) / 100.0,
  DATEADD(minute, value * 13, '2023-01-01'), CASE WHEN value % 3 = 0 THEN NULL ELSE value % 2 END, value % 50,
  CASE WHEN value % 5 = 0 THEN NULL ELSE 'note ' + CAST(value AS varchar(10)) END, value * 1.25
  FROM GENERATE_SERIES(1, 500);
GO
IF OBJECT_ID('sales') IS NOT NULL DROP TABLE sales;
CREATE TABLE sales (id int IDENTITY NOT NULL, region varchar(10) NULL, product nvarchar(30) NOT NULL, units int NULL,
  unit_price decimal(9,2) NULL, discount real NULL, sold_on date NOT NULL, rep_id smallint NULL, total float NULL);
INSERT INTO sales (region, product, units, unit_price, discount, sold_on, rep_id, total)
SELECT CASE ABS(CHECKSUM(NEWID())) % 5 WHEN 0 THEN NULL WHEN 1 THEN 'north' WHEN 2 THEN 'south' WHEN 3 THEN 'east' ELSE 'west' END,
  N'製品-' + CAST(ABS(CHECKSUM(NEWID())) % 1000 AS nvarchar(10)),
  CASE WHEN ABS(CHECKSUM(NEWID())) % 10 = 0 THEN NULL ELSE ABS(CHECKSUM(NEWID())) % 500 END,
  CAST(ABS(CHECKSUM(NEWID())) % 100000 / 100.0 AS decimal(9,2)), RAND(CHECKSUM(NEWID())),
  DATEADD(day, ABS(CHECKSUM(NEWID())) % 3650, '2015-01-01'), ABS(CHECKSUM(NEWID())) % 300,
  RAND(CHECKSUM(NEWID())) * 100000
FROM GENERATE_SERIES(1, 300);
GO
