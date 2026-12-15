-- Licensed to the Apache Software Foundation (ASF) under one or more
-- contributor license agreements.  See the NOTICE file distributed with
-- this work for additional information regarding copyright ownership.
-- The ASF licenses this file to You under the Apache License, Version 2.0
-- (the "License"); you may not use this file except in compliance with
-- the License.  You may obtain a copy of the License at
--
--     http://www.apache.org/licenses/LICENSE-2.0
--
-- Unless required by applicable law or agreed to in writing, software
-- distributed under the License is distributed on an "AS IS" BASIS,
-- WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
-- See the License for the specific language governing permissions and
-- limitations under the License.

\echo Use "ALTER EXTENSION catalogless UPDATE TO '1.2'" to load this file. \quit

CREATE FUNCTION catalogless_table_size_internal(text, integer, integer) RETURNS bigint
AS 'MODULE_PATHNAME', 'catalogless_table_size_internal'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION table_size(text) RETURNS bigint
AS 'MODULE_PATHNAME', 'catalogless_table_size'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

COMMENT ON FUNCTION table_size(text) IS
'Total bytes in the current catalogless table files across participating segments';
