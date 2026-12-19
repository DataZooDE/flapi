SET VARIABLE new_customer_id = gen_random_uuid()::VARCHAR;
SELECT * FROM bigquery_execute('{{{ conn.project_id }}}', concat('CALL `{{{ conn.project_id }}}.products.create_customer`(''', '{{{ params.name }}}', ''', ''', getvariable('new_customer_id'), ''')'));
SELECT * FROM bigquery_query('{{{ conn.project_id }}}', concat('SELECT * FROM {{{ conn.project_id }}}.products.customers WHERE customer_id = ''', getvariable('new_customer_id'), ''''))
