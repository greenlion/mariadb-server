# The tables of the inventory query (TPC-DS q39) for the tests of materialized
# views with common table expressions and derived tables.
#   $base_engine   the engine of the tables
--disable_query_log
eval CREATE TABLE warehouse (w_warehouse_sk INT NOT NULL PRIMARY KEY, w_warehouse_name VARCHAR(20)) ENGINE=$base_engine;
eval CREATE TABLE item (i_item_sk INT NOT NULL PRIMARY KEY, i_item_id CHAR(16)) ENGINE=$base_engine;
eval CREATE TABLE date_dim (d_date_sk INT NOT NULL PRIMARY KEY, d_year INT, d_moy INT, d_dom INT) ENGINE=$base_engine;
eval CREATE TABLE inventory (inv_date_sk INT NOT NULL, inv_item_sk INT NOT NULL, inv_warehouse_sk INT NOT NULL, inv_quantity_on_hand INT, PRIMARY KEY (inv_date_sk, inv_item_sk, inv_warehouse_sk)) ENGINE=$base_engine;
INSERT INTO warehouse VALUES (1, 'north'), (2, 'south'), (3, 'east');
INSERT INTO item SELECT seq, CONCAT('item', seq) FROM seq_1_to_30;
# two years, months 1 to 4, six days of each month
INSERT INTO date_dim SELECT 1000 + seq, 2001 + (seq DIV 24), 1 + ((seq DIV 6) MOD 4), 1 + (seq MOD 6) FROM seq_0_to_47;
# skewed quantities: the standard deviation of many groups is larger than the mean
INSERT INTO inventory
  SELECT d_date_sk, i_item_sk, w_warehouse_sk,
         IF((d_date_sk * 7 + i_item_sk * 3 + w_warehouse_sk) MOD 5 = 0, 900 + i_item_sk, (d_date_sk + i_item_sk) MOD 4)
  FROM date_dim, item, warehouse WHERE (i_item_sk + w_warehouse_sk + d_date_sk) MOD 7 <> 0;
--enable_query_log
--let $inv_query = with inv as (select w_warehouse_name,w_warehouse_sk,i_item_sk,d_moy ,stdev,mean, case mean when 0 then null else stdev/mean end cov from(select w_warehouse_name,w_warehouse_sk,i_item_sk,d_moy ,stddev_samp(inv_quantity_on_hand) stdev,avg(inv_quantity_on_hand) mean from inventory ,item ,warehouse ,date_dim where inv_item_sk = i_item_sk and inv_warehouse_sk = w_warehouse_sk and inv_date_sk = d_date_sk and d_year =2001 group by w_warehouse_name,w_warehouse_sk,i_item_sk,d_moy) foo where case mean when 0 then 0 else stdev/mean end > 1) select inv1.w_warehouse_sk,inv1.i_item_sk,inv1.d_moy,inv1.mean, inv1.cov ,inv2.w_warehouse_sk,inv2.i_item_sk,inv2.d_moy,inv2.mean, inv2.cov from inv inv1,inv inv2 where inv1.i_item_sk = inv2.i_item_sk and inv1.w_warehouse_sk =  inv2.w_warehouse_sk and inv1.d_moy=1
