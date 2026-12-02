/* .data and .sdata, of which BlamGX keeps a copy to run itself again */
PROVIDE_HIDDEN( __bgx_data_start = ADDR(.data) );
PROVIDE_HIDDEN( __bgx_data_end   = ADDR(.sdata) + SIZEOF(.sdata) );
