package android.accounts;

import android.os.Parcel;
import android.os.Parcelable;

/** Identity of an account registered with an Android account provider. */
public final class Account implements Parcelable {
    public final String name;
    public final String type;

    public Account(String name, String type) {
        if (name == null || name.isEmpty() || type == null || type.isEmpty()) {
            throw new IllegalArgumentException("Account name and type must be nonempty");
        }
        this.name = name;
        this.type = type;
    }

    public Account(Parcel parcel) {
        this(parcel.readString(), parcel.readString());
        parcel.readString();
    }

    @Override public boolean equals(Object other) {
        return other instanceof Account account && name.equals(account.name) && type.equals(account.type);
    }
    @Override public int hashCode() { return 31 * (31 * 17 + name.hashCode()) + type.hashCode(); }
    @Override public int describeContents() { return 0; }
    @Override public void writeToParcel(Parcel parcel, int flags) {
        parcel.writeString(name);
        parcel.writeString(type);
        parcel.writeString(null);
    }

    public static final Creator<Account> CREATOR = new Creator<Account>() {
        @Override public Account createFromParcel(Parcel parcel) { return new Account(parcel); }
        @Override public Account[] newArray(int size) { return new Account[size]; }
    };
}
