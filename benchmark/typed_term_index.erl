-module(typed_term_index).
-export([main/1]).

run([], _, _) -> ok;
run([Index | Rest], Keys, Table) ->
    Index = ets:lookup_element(Table, element(Index + 1, Keys), 2),
    run(Rest, Keys, Table).

member(Index) ->
    Number = 1000000000 + Index div 2,
    case Index rem 2 of
        0 -> integer_to_binary(Number);
        1 -> Number
    end.

main([Size, Input]) ->
    Table = ets:new(members, [set, public]),
    true = ets:insert_new(Table, [{<<"3">>, 0}, {3, 1}, {3.0, 2}, {true, 3}, {1, 4}]),
    5 = ets:info(Table, size),
    true = ets:delete_all_objects(Table),
    Count = list_to_integer(Size),
    Members = lists:seq(0, Count - 1),
    Keys = list_to_tuple([member(Index) || Index <- Members]),
    true = ets:insert_new(Table, [{element(Index + 1, Keys), Index} || Index <- Members]),
    Count = ets:info(Table, size),
    {ok, Bytes} = file:read_file(Input),
    Order = [Index || <<Index:32/little>> <= Bytes],
    ok = run(Members, Keys, Table),
    Start = erlang:monotonic_time(nanosecond),
    ok = run(Order, Keys, Table),
    Elapsed = erlang:monotonic_time(nanosecond) - Start,
    io:format("lookup,~B,~B~n", [length(Order), Elapsed]),
    halt().
