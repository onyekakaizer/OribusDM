/* OribusDM - PS4 download manager
 * clear_confirmation.hpp - two-step confirmation for [R2] "clear finished".
 *
 * Clearing the queue is a destructive-looking action, so the controller asks
 * first: D-Pad picks between [Clear] and [Back], CROSS confirms, CIRCLE backs
 * out. Only completed/failed entries are removed and no file on disk is ever
 * touched.
 *
 * Pure state machine so the input handling can be unit tested.
 */
#ifndef ORIBUS_CLEAR_CONFIRMATION_HPP
#define ORIBUS_CLEAR_CONFIRMATION_HPP

namespace oribus {

enum class ClearChoice
{
    Clear = 0,
    Back = 1
};

enum class ClearAction
{
    None,   // modal not open / no decision yet
    Close,  // dismissed without clearing
    Apply   // confirmed: clear completed/failed entries
};

struct ClearConfirmState
{
    bool open = false;
    ClearChoice choice = ClearChoice::Back;   // safest default
};

inline void clear_confirm_open(ClearConfirmState &state)
{
    state.open = true;
    state.choice = ClearChoice::Back;
}

// direction: -1 = D-Pad left, +1 = D-Pad right, 0 = no movement.
inline ClearAction clear_confirm_input(ClearConfirmState &state, int direction,
                                       bool cross_pressed, bool circle_pressed)
{
    if (!state.open)
        return ClearAction::None;

    if (circle_pressed)
    {
        state.open = false;
        return ClearAction::Close;
    }

    if (direction < 0)
        state.choice = ClearChoice::Clear;
    else if (direction > 0)
        state.choice = ClearChoice::Back;

    if (cross_pressed)
    {
        state.open = false;
        return state.choice == ClearChoice::Clear ? ClearAction::Apply : ClearAction::Close;
    }

    return ClearAction::None;
}

} // namespace oribus

#endif // ORIBUS_CLEAR_CONFIRMATION_HPP
